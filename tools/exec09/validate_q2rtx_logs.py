#!/usr/bin/env python3
"""Validate one fresh Q2RTX/Proton observation without ambiguous matches."""

from __future__ import annotations

import argparse
import ast
from decimal import Decimal, InvalidOperation
import json
import os
from pathlib import Path
import re
import stat
import sys


class ValidationError(RuntimeError):
    pass


FAULT = re.compile(
    r"VK_ERROR_DEVICE_\s*LOST|device\s+lost|fatal\s+error|"
    r"LD_PRELOAD.*cannot be preloaded|cannot be preloaded.*LD_PRELOAD",
    re.IGNORECASE)
TIMESTAMP_PREFIX = re.compile(
    r"^\[[0-9]{4}-[0-9]{2}-[0-9]{2} "
    r"[0-9]{2}:[0-9]{2}(?::[0-9]{2})?\]\s+")
TIMESTAMP_TOKEN = re.compile(
    r"\[[0-9]{4}-[0-9]{2}-[0-9]{2} "
    r"[0-9]{2}:[0-9]{2}(?::[0-9]{2})?\]\s*")
TIMESTAMP = (
    r"(?:\[[0-9]{4}-[0-9]{2}-[0-9]{2} "
    r"[0-9]{2}:[0-9]{2}(?::[0-9]{2})?\]\s+)?")
TIMEREFRESH = re.compile(
    TIMESTAMP +
    r"(?P<seconds>[0-9]+(?:\.[0-9]+)?) seconds "
    r"\((?P<fps>[0-9]+(?:\.[0-9]+)?) fps\)")
COMPACT_TIMEREFRESH = re.compile(
    r"(?P<seconds>[+-]?[0-9]+(?:\.[0-9]+)?)seconds"
    r"\((?P<fps>[+-]?[0-9]+(?:\.[0-9]+)?)fps\)", re.IGNORECASE)
SYNC_SIGNAL = re.compile(
    r"(?:wineserver\s*:\s*using\s+.*synchronization\.?|"
    r"(?:e|f|nt)sync\s*:\s*.*up\s+and\s+running\.?)", re.IGNORECASE)
SERVER_SYNC = "wineserver: using server-side synchronization."
LOW_FD_WARNING = re.compile(
    r"warning\s*:\s*low\s+file\s+descriptor\s+limit", re.IGNORECASE)
MARKERS = (
    "Engine version: q2rtx 1.8.1-master-2ab526ae, built on Dec 10 2025",
    "Using VK_KHR_ray_query",
    "FP16 support: yes",
    r"Loaded game library from .\baseq2\gamex86_64.dll",
    "SpawnServer: demo1",
    "Outer Base",
    "loading demo1",
    "==== ShutdownGame ====",
)
PROTON_VERSION = "Proton: 1796831738 experimental-11.0-20261209-x86_64"
EXPECTED_COMMAND = [
    "./q2rtx.exe", "+set", "vid_fullscreen", "0", "+set",
    "vid_geometry", "1280x720+100+100", "+set", "vid_vsync", "0",
    "+set", "drs_enable", "0", "+set", "cl_async", "1", "+set",
    "cl_maxfps", "0", "+set", "r_maxfps", "0", "+set", "flt_enable",
    "1", "+set", "pt_num_bounce_rays", "1", "+set", "scr_fps", "1",
    "+map", "demo1",
] + ["+wait"] * 120 + ["+timerefresh"] + ["+wait"] * 60 + [
    "+timerefresh", "+quit"]


def read_regular_text(path: Path, label: str) -> str:
    """Read one nonblocking regular file without following a leaf symlink."""
    flags = (os.O_RDONLY | getattr(os, "O_NOFOLLOW", 0) |
             getattr(os, "O_NONBLOCK", 0))
    descriptor = os.open(path, flags)
    try:
        before = os.fstat(descriptor)
        if not stat.S_ISREG(before.st_mode):
            raise ValidationError(f"{label} is not a regular file")
        if before.st_nlink != 1:
            raise ValidationError(f"{label} is multiply linked")
        chunks = []
        while True:
            chunk = os.read(descriptor, 1024 * 1024)
            if not chunk:
                break
            chunks.append(chunk)
        after = os.fstat(descriptor)
        identity = (before.st_dev, before.st_ino, before.st_mode,
                    before.st_nlink, before.st_size, before.st_mtime_ns,
                    before.st_ctime_ns)
        final_identity = (after.st_dev, after.st_ino, after.st_mode,
                          after.st_nlink, after.st_size, after.st_mtime_ns,
                          after.st_ctime_ns)
        if identity != final_identity:
            raise ValidationError(f"{label} changed while being read")
        return b"".join(chunks).decode("utf-8", errors="strict")
    finally:
        os.close(descriptor)


def payload(line: str) -> str:
    return TIMESTAMP_PREFIX.sub("", line)


def normalized(line: str) -> str:
    return re.sub(r"\s+", " ", line.strip())


def semantic(content: str) -> str:
    return normalized(TIMESTAMP_TOKEN.sub("", content))


def compact_semantic(content: str) -> str:
    """Remove trusted timestamps and all whitespace for split-token checks."""
    return re.sub(r"\s+", "", TIMESTAMP_TOKEN.sub("", content)).casefold()


def write_new_regular(path: Path, content: str, label: str) -> None:
    flags = (os.O_WRONLY | os.O_CREAT | os.O_EXCL |
             getattr(os, "O_NOFOLLOW", 0) | getattr(os, "O_NONBLOCK", 0))
    descriptor = os.open(path, flags, 0o444)
    try:
        payload_bytes = content.encode("utf-8")
        written = 0
        while written < len(payload_bytes):
            count = os.write(descriptor, payload_bytes[written:])
            if count <= 0:
                raise ValidationError(f"unable to write {label}")
            written += count
        os.fsync(descriptor)
    finally:
        os.close(descriptor)


def validate(console: str, proton: str, process: str,
             requested_sync: str) -> dict:
    if requested_sync not in {"server", "esync"}:
        raise ValidationError("invalid requested synchronization")
    if any("\0" in content for content in (console, proton, process)):
        raise ValidationError("NUL byte in workload evidence")
    console_lines = console.splitlines()
    console_semantic = semantic(console)
    console_compact = compact_semantic(console)
    marker_positions = []
    for marker in MARKERS:
        marker_normalized = normalized(marker)
        marker_compact = compact_semantic(marker)
        if (console_semantic.count(marker_normalized) != 1 or
                console_compact.count(marker_compact) != 1):
            raise ValidationError(f"expected one semantic console marker: {marker}")
        candidates = [index for index, line in enumerate(console_lines)
                      if marker in payload(line) or
                      normalized(payload(line)) == marker_normalized]
        matches = [index for index in candidates
                   if payload(console_lines[index]) == marker]
        if len(candidates) != 1 or len(matches) != 1:
            raise ValidationError(f"expected one exact console marker: {marker}")
        marker_positions.append(matches[0])
    if marker_positions != sorted(marker_positions):
        raise ValidationError("console markers are out of order")
    identity_patterns = {
        "engine version": (re.compile(
            r"^\s*Engine\s+version\s*:", re.IGNORECASE),
            "console", MARKERS[0]),
        "map spawn": (re.compile(
            r"^\s*SpawnServer\s*:", re.IGNORECASE),
            "console", "SpawnServer: demo1"),
        "map loading": (re.compile(
            r"^\s*loading\s+", re.IGNORECASE),
            "console", "loading demo1"),
        "Proton version": (re.compile(
            r"^\s*Proton\s*:", re.IGNORECASE),
            "proton", PROTON_VERSION),
        "Steam application ID": (re.compile(
            r"^\s*SteamGameId\s*:", re.IGNORECASE),
            "proton", "SteamGameId: 1089130"),
        "Proton command": (re.compile(
            r"^\s*Command\s*:", re.IGNORECASE),
            "proton", f"Command: {EXPECTED_COMMAND!r}"),
    }
    payload_lines = [payload(line) for line in console_lines]
    proton_lines = proton.splitlines()
    identity_sources = {
        "console": payload_lines,
        "proton": proton_lines,
        "process": process.splitlines(),
    }
    identity_records: dict[str, list[tuple[str, str]]] = {}
    for label, (pattern, expected_source, expected) in identity_patterns.items():
        records = [
            (source, line) for source, lines in identity_sources.items()
            for line in lines
            if pattern.match(TIMESTAMP_TOKEN.sub("", line))
        ]
        if records != [(expected_source, expected)]:
            raise ValidationError(f"ambiguous workload identity for {label}")
        identity_records[label] = records
    # Exact line records above establish the required values.  Independently
    # count each field key after removing trusted timestamps and all
    # whitespace, so a contradictory record cannot hide across line breaks.
    compact_identity_sources = {
        source: compact_semantic(content) for source, content in (
            ("console", console), ("proton", proton), ("process", process))
    }
    identity_keys = {
        "engine version": r"engineversion:",
        "map spawn": r"spawnserver:",
        # Match the key without consuming its value. Otherwise adjacent
        # `loading demo1` and split `load\ning demo2` records collapse into
        # one greedy match after whitespace removal.
        "map loading": r"loading(?=[a-z0-9_.-])",
        "Proton version": r"proton:",
        "Steam application ID": r"steamgameid:",
        "Proton command": r"command:",
        "FP16 support": r"fp16support:",
        "loaded game library": r"loadedgamelibraryfrom",
    }
    for label, pattern in identity_keys.items():
        count = sum(len(re.findall(pattern, content, re.IGNORECASE))
                    for content in compact_identity_sources.values())
        if count != 1:
            raise ValidationError(f"ambiguous split workload identity for {label}")
    command_lines = [identity_records["Proton command"][0][1]]
    try:
        observed_command = ast.literal_eval(command_lines[0][len("Command: "):])
    except (SyntaxError, ValueError) as error:
        raise ValidationError("malformed Proton command record") from error
    if observed_command != EXPECTED_COMMAND:
        raise ValidationError("Proton workload command differs")
    for name, content in (
            ("console", console), ("proton", proton), ("process", process)):
        compact = compact_semantic(content)
        if (FAULT.search(semantic(content)) or
                any(token in compact for token in (
                    "vk_error_device_lost", "devicelost", "fatalerror",
                    "ld_preloadcannotbepreloaded",
                    "cannotbepreloadedld_preload"))):
            raise ValidationError(f"graphics fault in {name} log")

    compact_measurements = list(COMPACT_TIMEREFRESH.finditer(console_compact))
    # Count the semantic field names independently of the numeric grammar.
    # This rejects a third truncated, non-finite, or sign-split record instead
    # of silently selecting only the two well-formed measurements.
    if (console_compact.count("seconds") != 2 or
            console_compact.count("fps") != 2 or
            len(compact_measurements) != 2):
        raise ValidationError("expected exactly two semantic timerefresh measurements")
    for match in compact_measurements:
        try:
            compact_seconds = Decimal(match.group("seconds"))
            compact_fps = Decimal(match.group("fps"))
        except InvalidOperation as error:
            raise ValidationError("malformed semantic timerefresh decimal") from error
        if (not compact_seconds.is_finite() or not compact_fps.is_finite() or
                compact_seconds <= 0 or compact_fps <= 0):
            raise ValidationError(
                "semantic timerefresh values must be finite and positive")
    candidate_lines = [
        (index, line) for index, line in enumerate(console_lines)
        if re.search(r"seconds|fps", line, re.IGNORECASE)]
    if len(candidate_lines) != 2:
        raise ValidationError("expected exactly two timerefresh measurements")
    measurements = []
    measurement_positions = []
    for index, line in candidate_lines:
        match = TIMEREFRESH.fullmatch(line)
        if match is None:
            raise ValidationError("malformed timerefresh measurement")
        try:
            seconds = Decimal(match.group("seconds"))
            fps = Decimal(match.group("fps"))
        except InvalidOperation as error:
            raise ValidationError("malformed timerefresh decimal") from error
        if (not seconds.is_finite() or not fps.is_finite() or
                seconds <= 0 or fps <= 0 or
                seconds > Decimal("86400") or fps > Decimal("1000000")):
            raise ValidationError("timerefresh values must be finite and positive")
        measurement_positions.append(index)
        measurements.append({"seconds": str(seconds), "fps": str(fps)})
    outer_base = marker_positions[MARKERS.index("Outer Base")]
    loading = marker_positions[MARKERS.index("loading demo1")]
    shutdown = marker_positions[MARKERS.index("==== ShutdownGame ====")]
    if not all(outer_base < loading < index < shutdown
               for index in measurement_positions):
        raise ValidationError("timerefresh measurements are out of order")

    exact_server_lines = [line for line in proton.splitlines()
                          if line == SERVER_SYNC]
    if len(exact_server_lines) != 1:
        raise ValidationError("expected one exact server synchronization line")
    signals = []
    for source, content in (
            ("console", console), ("proton", proton), ("process", process)):
        for match in SYNC_SIGNAL.finditer(semantic(content)):
            signals.append((source, normalized(match.group(0))))
    if signals != [("proton", SERVER_SYNC)]:
        raise ValidationError(
            f"ambiguous synchronization evidence: {signals!r}")
    compact_signals = []
    compact_server = compact_semantic(SERVER_SYNC)
    for source, content in (
            ("console", console), ("proton", proton), ("process", process)):
        compact = compact_semantic(content)
        compact_signals.extend((source, match.group(0)) for match in re.finditer(
            r"(?:wineserver:using.*?synchronization\.?|"
            r"(?:e|f|nt)sync:.*?upandrunning\.?)", compact))
    if compact_signals != [("proton", compact_server)]:
        raise ValidationError(
            f"ambiguous compact synchronization evidence: {compact_signals!r}")
    if requested_sync == "esync":
        for source, content in (
                ("console", console), ("proton", proton),
                ("process", process)):
            if (LOW_FD_WARNING.search(semantic(content)) or
                    "warning:lowfiledescriptorlimit" in
                    compact_semantic(content)):
                raise ValidationError(
                    f"ESYNC request retained the low-FD warning in {source}")

    return {
        "requested_sync": requested_sync,
        "observed_sync": "server",
        "timerefresh": measurements,
        "requested_geometry": "1280x720+100+100",
        "observed_geometry": "NOT_EMITTED_BY_WORKLOAD",
        "host_xid_check": "OUTSTANDING",
    }


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--console", type=Path, required=True)
    parser.add_argument("--proton", type=Path, required=True)
    parser.add_argument("--process", type=Path, required=True)
    parser.add_argument("--requested-sync", choices=("server", "esync"),
                        required=True)
    parser.add_argument("--timerefresh-out", type=Path)
    parser.add_argument("--sync-proof-out", type=Path)
    args = parser.parse_args()
    try:
        console = read_regular_text(args.console, "console log")
        proton = read_regular_text(args.proton, "Proton log")
        process = read_regular_text(args.process, "process log")
        result = validate(console, proton, process, args.requested_sync)
        if args.timerefresh_out is not None:
            measurements = [line for line in console.splitlines()
                            if TIMEREFRESH.fullmatch(line)]
            write_new_regular(args.timerefresh_out,
                              "\n".join(measurements) + "\n",
                              "timerefresh evidence")
        if args.sync_proof_out is not None:
            write_new_regular(args.sync_proof_out, SERVER_SYNC + "\n",
                              "synchronization proof")
    except (OSError, UnicodeError, ValidationError) as error:
        print(f"Q2RTX_EVIDENCE_HOLD: {error}", file=sys.stderr)
        return 1
    print(json.dumps(result, sort_keys=True, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
