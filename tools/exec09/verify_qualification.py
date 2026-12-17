#!/usr/bin/env python3
"""Fail-closed verifier for the checked-in EXEC09 qualification contract."""

from __future__ import annotations

import argparse
from decimal import Decimal
import hashlib
import json
import os
from pathlib import Path
import re
import stat
import subprocess
import sys


SHA256 = re.compile(r"[0-9a-f]{64}")
SCHEMA = "exec09-live-qualification/v1"
EXPECTED_COMMIT = "a3171dcd386cea8ee2fe9e34bef5ead228fba236"
EXPECTED_SOURCE_FILES = {
    "kernel-illumos/nvidia/nvidia_dma.c":
        "177156efd33c337869c0f5874b0a19015ff5a03399153f99b4f75c5e00a74ede",
    "kernel-illumos/nvidia/nvidia_dma_abort_impl.h":
        "1670601219876b6e61e64dc2520f4770294388a039c16f0f8a5a817c03bdee58",
    "kernel-illumos/tests/dma/Makefile":
        "4b1de6983c756b2c764c04074115e6df2a81f44414ee51c129933f09f0fc65f8",
    "kernel-illumos/tests/dma/test_unmap_alloc.c":
        "8ee730598259861934159045b1f8d97ba7094d11d37b46a8302a426b2133f271",
    "kernel-illumos/tests/dma/test_vmm_four_page_wc.py":
        "8b27db42806b5c5ac51c50f9ba8c022812ea1e25d1c1720ef95585a246359ab4",
    "src/nvidia/inc/kernel/gpu/mem_mgr/gpu_vaspace.h":
        "38852459ec07e775c5862659b88af9af2f4e99f82cdf01677ceaafade30e381c",
    "src/nvidia/inc/kernel/gpu/mem_mgr/gpu_vaspace_checked.h":
        "7008609c1e7464aee3d614c6c59bdf69fa5b52f28bf78ad096ceeabd01653a39",
    "src/nvidia/inc/kernel/mem_mgr/gpu_vaspace.h":
        "3085856e6e6fb971df0124a9a9de1c8de436eb79cfd97bc2f587cad1933de5d9",
    "src/nvidia/inc/kernel/rmapi/mapping_list.h":
        "adfafd7111fd009bb908eff3a5c855d62f07ce4c7734d459915b006cf89ea37a",
    "src/nvidia/src/kernel/gpu/mem_mgr/arch/maxwell/virt_mem_allocator_gm107.c":
        "9d13b5b82f95c0685c71b3fb885fec0d7cc048797768cadd0891fb12643bfc67",
    "src/nvidia/src/kernel/mem_mgr/gpu_vaspace.c":
        "a2a84295f07956abf9c32afc89718d6f2bbe5d144c0625ea5df9f5c3ff22515f",
    "src/nvidia/src/kernel/mem_mgr/virtual_mem.c":
        "0af2fe1c92a8053a46d238afc75e90999be12c87a5ed7f6e617c9afb896fa61c",
    "src/nvidia/src/libraries/resserv/src/rs_server.c":
        "46199a1fd65bfd7a5c73d6a136cd880374b3f4a596fb861f1192701b8a9dacf1",
}
EXPECTED_ARTIFACTS = {
    "q2rtx.exe":
        "2be03e86b51519944f992623ac41635499ad967a28fdbbf4bc28b5ea367a7f58",
    "baseq2/gamex86_64.dll":
        "53808964d04caf78d4a4fa4f3545873b292ff67ca3e5b7191e052646815bcf48",
    "proton":
        "6cff3996c03ee184b1511f6bf2e1f5d91abddea7a5bfd98be53966ca9e9bee97",
    "memfd-shim.so":
        "bbc6f369ca8d60bba7e684b3cbb5eee5e85e6bcb2302778be23c16f1d9d9f199",
}
EXPECTED_EVIDENCE = {
    "q2rtx_report_sha256":
        "83b3c8cc8fb45dbdb3ad992a4591e01d0e812f755f0cc85be2a59beda0e3cdea",
    "q2rtx_evidence_manifest_sha256":
        "00202bcee7863c322587629f77648bf46de99f9fca095d0fb4456ba935eadc94",
    "sync_report_sha256":
        "8561d4bc1e57fc52cced782d9546b4305b65213a5d7d0c5b22bfbc0ad4e7b2e3",
    "sync_evidence_manifest_sha256":
        "df4e164e74ae4fbe3d7fb0fd3dc749e591d498f42224f1401046cdd755b7e7c2",
}
EXPECTED_RUNS = [
    {
        "id": "04-A", "requested_sync": "server", "actual_sync": "server",
        "nofile": 65536,
        "fps": [Decimal("178.025024"), Decimal("173.207031")],
        "mean_fps": Decimal("175.6160275"),
    },
    {
        "id": "05-B", "requested_sync": "esync", "actual_sync": "server",
        "nofile": 524288,
        "fps": [Decimal("175.824158"), Decimal("175.582977")],
        "mean_fps": Decimal("175.7035675"),
    },
]
EXPECTED_MEASUREMENT_WINDOW = {
    "start": "2026-12-16T22:46:37Z",
    "final_reconciliation": "2026-12-16T22:49:38Z",
}
EXPECTED_PLATFORM = {
    "host": "SmartOS",
    "zone_brand": "lx",
    "gpu": "NVIDIA GeForce RTX 2080 Ti",
    "driver": "615.71.09",
    "display": "Xorg :1",
    "workload_resolution": "1280x720",
}
EXPECTED_MILESTONES = {
    "windows_x86_64_game": True,
    "proton_11": True,
    "vulkan_ray_query": True,
    "fp16": True,
    "q2rtx_demo1_outer_base": True,
    "manual_zombie_reconciliation": True,
    "recovery_completed": True,
    "nvidia_xid": False,
    "vulkan_device_loss": False,
}
EXPECTED_RECOVERY = [
    "Reconcile exited Wine and Q2RTX tasks; the 04-A harness initially reported HOLD before both game processes became zombies.",
    "Restore all six experimental LX gates to zero.",
    "Stop the task Xorg, Openbox, and session D-Bus processes.",
    "Unmount the synthetic PCI LOFS view and remove its transient source.",
    "Reboot the LX zone and verify that its normal sysfs mount returns.",
    "Verify that no Steam, Proton, or Q2RTX process remains and review host NVIDIA Xid evidence.",
    "If the Steam runtime files were modified, restore all three pinned originals and verify their hashes.",
    "Remove the temporary /dev/shm mount when the workload session created one.",
]
EXPECTED_LIMITATIONS = [
    "The result does not qualify PE32 Vulkan or OpenGL workloads.",
    "The run did not qualify physical audio or persistent input handling.",
    "ESYNC was not available and NTSYNC cannot run without a reviewed /dev/ntsync implementation.",
    "The live evidence archives remain external to Git and must be retained by their recorded SHA-256 manifests.",
]
Q2_MANIFEST_PREFIX = (
    "open615-integration/steam-proton-20261213/"
    "exec09-proton-q2rtx-live-20261216/")


class VerificationError(RuntimeError):
    pass


def require(condition: bool, message: str) -> None:
    if not condition:
        raise VerificationError(message)


def exact(actual, expected) -> bool:
    if type(actual) is not type(expected):
        return False
    if isinstance(expected, dict):
        return (actual.keys() == expected.keys() and
                all(exact(actual[key], value)
                    for key, value in expected.items()))
    if isinstance(expected, list):
        return (len(actual) == len(expected) and
                all(exact(left, right)
                    for left, right in zip(actual, expected)))
    return actual == expected


def reject_duplicate_keys(pairs):
    result = {}
    for key, value in pairs:
        if key in result:
            raise VerificationError(f"duplicate JSON key: {key}")
        result[key] = value
    return result


def reject_json_constant(value: str):
    raise VerificationError(f"invalid JSON constant: {value}")


def loads_strict(content: str):
    return json.loads(content, object_pairs_hook=reject_duplicate_keys,
                      parse_float=Decimal,
                      parse_constant=reject_json_constant)


def git_environment() -> dict:
    environment = os.environ.copy()
    environment["GIT_NO_LAZY_FETCH"] = "1"
    return environment


def digest(path: Path) -> str:
    hasher = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            hasher.update(chunk)
    return hasher.hexdigest()


def checked_directory(path: Path, label: str) -> Path:
    """Return an absolute directory after rejecting every symlink component."""
    raw = Path(path)
    if raw.is_absolute():
        current = Path(raw.anchor)
        parts = raw.parts[1:]
    else:
        current = Path.cwd()
        parts = raw.parts
    descended = False
    for part in parts:
        if part in ("", "."):
            continue
        if part == "..":
            require(not descended,
                    f"{label} contains an embedded parent traversal: {path}")
            current = current.parent
            continue
        current /= part
        descended = True
        require(not current.is_symlink(), f"{label} contains a symlink: {current}")
        require(current.is_dir(),
                f"{label} component is not a directory: {current}")
    require(current.is_dir(), f"{label} is not a directory")
    return current


def open_checked_directory(path: Path, label: str) -> tuple[Path, int, tuple[int, int]]:
    checked = checked_directory(path, label)
    before = os.lstat(checked)
    flags = (os.O_RDONLY | getattr(os, "O_DIRECTORY", 0) |
             getattr(os, "O_NOFOLLOW", 0))
    descriptor = os.open(checked, flags)
    try:
        metadata = os.fstat(descriptor)
        identity = (metadata.st_dev, metadata.st_ino)
        require(stat.S_ISDIR(metadata.st_mode), f"{label} is not a directory")
        require(identity == (before.st_dev, before.st_ino),
                f"{label} changed while opening")
        return checked, descriptor, identity
    except Exception:
        os.close(descriptor)
        raise


def require_directory_identity(path: Path, identity: tuple[int, int],
                               label: str) -> None:
    # Rewalk the supplied spelling as well as checking the leaf.  Otherwise a
    # replaced symlink ancestor can preserve the final inode while changing
    # which path the caller actually named.
    checked = checked_directory(path, label)
    metadata = os.lstat(checked)
    require(stat.S_ISDIR(metadata.st_mode), f"{label} was replaced")
    require((metadata.st_dev, metadata.st_ino) == identity,
            f"{label} changed during verification")


def read_unlinked_file(path: Path, label: str) -> bytes:
    """Read one regular, single-link file through a no-follow descriptor."""
    flags = (os.O_RDONLY | getattr(os, "O_NOFOLLOW", 0) |
             getattr(os, "O_NONBLOCK", 0))
    descriptor = os.open(path, flags)
    try:
        metadata = os.fstat(descriptor)
        require(stat.S_ISREG(metadata.st_mode), f"{label} is not regular")
        require(metadata.st_nlink == 1, f"{label} is multiply linked")
        chunks = []
        while True:
            chunk = os.read(descriptor, 1024 * 1024)
            if not chunk:
                break
            chunks.append(chunk)
        return b"".join(chunks)
    finally:
        os.close(descriptor)


def open_relative_unlinked_file(root_fd: int, relative: Path,
                                label: str) -> int:
    require(not relative.is_absolute() and relative.parts and
            ".." not in relative.parts,
            f"unsafe {label}: {relative}")
    directory_fd = os.dup(root_fd)
    try:
        directory_flags = (os.O_RDONLY | getattr(os, "O_DIRECTORY", 0) |
                           getattr(os, "O_NOFOLLOW", 0))
        for part in relative.parts[:-1]:
            child_fd = os.open(part, directory_flags, dir_fd=directory_fd)
            os.close(directory_fd)
            directory_fd = child_fd
        file_flags = (os.O_RDONLY | getattr(os, "O_NOFOLLOW", 0) |
                      getattr(os, "O_NONBLOCK", 0))
        descriptor = os.open(relative.parts[-1], file_flags,
                             dir_fd=directory_fd)
        try:
            metadata = os.fstat(descriptor)
            require(stat.S_ISREG(metadata.st_mode), f"{label} is not regular")
            require(metadata.st_nlink == 1, f"{label} is multiply linked")
            return descriptor
        except Exception:
            os.close(descriptor)
            raise
    finally:
        os.close(directory_fd)


def read_descriptor(descriptor: int) -> bytes:
    os.lseek(descriptor, 0, os.SEEK_SET)
    chunks = []
    while True:
        chunk = os.read(descriptor, 1024 * 1024)
        if not chunk:
            break
        chunks.append(chunk)
    return b"".join(chunks)


def read_relative_unlinked_file(root_fd: int, relative: Path,
                                label: str) -> bytes:
    descriptor = open_relative_unlinked_file(root_fd, relative, label)
    try:
        return read_descriptor(descriptor)
    finally:
        os.close(descriptor)


def snapshot_relative_file(root_fd: int, relative: Path, label: str,
                           expected: str) -> dict:
    descriptor = open_relative_unlinked_file(root_fd, relative, label)
    try:
        metadata = os.fstat(descriptor)
        require(metadata.st_nlink == 1, f"{label} became multiply linked")
        identity = (
            metadata.st_dev, metadata.st_ino, metadata.st_mode,
            metadata.st_nlink, metadata.st_size, metadata.st_mtime_ns,
            metadata.st_ctime_ns)
        content = read_descriptor(descriptor)
        middle = os.fstat(descriptor)
        second = read_descriptor(descriptor)
        final = os.fstat(descriptor)
        middle_identity = (
            middle.st_dev, middle.st_ino, middle.st_mode,
            middle.st_nlink, middle.st_size, middle.st_mtime_ns,
            middle.st_ctime_ns)
        final_identity = (
            final.st_dev, final.st_ino, final.st_mode,
            final.st_nlink, final.st_size, final.st_mtime_ns,
            final.st_ctime_ns)
        require(identity == middle_identity == final_identity,
                f"{label} changed while capturing snapshot")
        require(content == second,
                f"{label} content changed while capturing snapshot")
        require(hashlib.sha256(content).hexdigest() == expected,
                f"{label} drift")
        return {
            "fd": descriptor, "relative": relative, "label": label,
            "expected": expected, "identity": identity, "content": content,
        }
    except Exception:
        os.close(descriptor)
        raise


def verify_file_snapshot(root_fd: int, snapshot: dict) -> None:
    descriptor = snapshot["fd"]
    metadata = os.fstat(descriptor)
    identity = (
        metadata.st_dev, metadata.st_ino, metadata.st_mode,
        metadata.st_nlink, metadata.st_size, metadata.st_mtime_ns,
        metadata.st_ctime_ns)
    require(identity == snapshot["identity"],
            f"{snapshot['label']} metadata changed")
    require(hashlib.sha256(read_descriptor(descriptor)).hexdigest() ==
            snapshot["expected"], f"{snapshot['label']} changed")
    current = open_relative_unlinked_file(
        root_fd, snapshot["relative"], snapshot["label"])
    try:
        current_metadata = os.fstat(current)
        require((current_metadata.st_dev, current_metadata.st_ino) ==
                identity[:2], f"{snapshot['label']} path changed")
    finally:
        os.close(current)


def require_unlinked_path(base: Path, relative: Path, label: str) -> Path:
    current = base
    for part in relative.parts:
        current /= part
        require(not current.is_symlink(), f"linked {label}: {relative}")
    return current


def committed_digest(repo: Path, commit: str, relative: str) -> str:
    content = subprocess.run(
        ["git", "show", f"{commit}:{relative}"], cwd=repo, check=True,
        stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        env=git_environment()).stdout
    return hashlib.sha256(content).hexdigest()


def manifest_inventory(content: bytes, prefix: str = "") -> list[tuple[str, Path, str]]:
    seen = set()
    inventory = []
    for number, line in enumerate(
            content.decode("utf-8", errors="strict").splitlines(), 1):
        match = re.fullmatch(r"([0-9a-f]{64})  (.+)", line)
        require(match is not None, f"malformed manifest line {number}")
        expected, name = match.groups()
        if name.startswith("./"):
            name = name[2:]
        require(name.startswith(prefix), f"manifest prefix mismatch: {name}")
        name = name[len(prefix):]
        relative = Path(name)
        require(not relative.is_absolute() and ".." not in relative.parts,
                f"unsafe manifest path: {name}")
        require(name not in seen, f"duplicate manifest path: {name}")
        seen.add(name)
        inventory.append((name, relative, expected))
    require(inventory, "empty evidence manifest")
    return inventory


def verify_manifest(manifest: Path, base: Path, prefix: str = "",
                    content: bytes | None = None,
                    root_fd: int | None = None) -> int:
    if content is None:
        content = read_unlinked_file(manifest, "evidence manifest")
    inventory = manifest_inventory(content, prefix)
    for name, relative, expected in inventory:
        if root_fd is None:
            path = require_unlinked_path(base, relative, "evidence path")
            require(path.is_file(),
                    f"missing or linked evidence file: {name}")
            require(path.stat().st_nlink == 1,
                    f"multiply linked evidence file: {name}")
            actual = digest(path)
        else:
            payload = read_relative_unlinked_file(
                root_fd, relative, f"evidence file {name}")
            actual = hashlib.sha256(payload).hexdigest()
        require(actual == expected, f"evidence drift: {name}")
    return len(inventory)


def verify(repo: Path, contract: dict) -> None:
    require(set(contract) == {
        "schema", "decision", "qualification_date",
        "measurement_window_utc", "implementation", "platform",
        "artifacts", "milestones", "performance", "evidence",
        "recovery_obligations", "limitations"},
        "top-level contract inventory differs from v1")
    require(contract.get("schema") == SCHEMA, "unknown schema")
    require(contract.get("decision") ==
            "OBSERVED_PASS_SOURCE_BINDING_UNPROVEN",
            "unexpected decision")
    require(contract.get("qualification_date") == "2026-12-16",
            "unexpected qualification date")
    require(exact(contract.get("measurement_window_utc"),
                  EXPECTED_MEASUREMENT_WINDOW),
            "measurement window differs from v1")

    implementation = contract.get("implementation")
    require(isinstance(implementation, dict), "missing implementation")
    commit = implementation.get("commit", "")
    require(commit == EXPECTED_COMMIT, "unexpected implementation commit")
    require(set(implementation) == {
        "commit", "branch", "vendor_version",
        "live_module_source_binding", "files"},
        "implementation fields differ from v1")
    require(implementation.get("branch") ==
            "nvidia/rtx615-cache56-visibility",
            "unexpected implementation branch")
    require(implementation.get("vendor_version") == "615.71.09",
            "unexpected vendor version")
    require(implementation.get("live_module_source_binding") ==
            "NOT_INDEPENDENTLY_PROVEN",
            "source binding limitation is missing")
    subprocess.run(
        ["git", "cat-file", "-e", f"{commit}^{{commit}}"],
        cwd=repo, check=True, stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL, env=git_environment())

    files = implementation.get("files")
    require(exact(files, EXPECTED_SOURCE_FILES),
            "implementation inventory differs from v1")
    for relative, expected in sorted(files.items()):
        require(bool(SHA256.fullmatch(expected)),
                f"invalid source digest: {relative}")
        require(committed_digest(repo, commit, relative) == expected,
                f"committed source drift: {relative}")

    artifacts = contract.get("artifacts")
    require(exact(artifacts, EXPECTED_ARTIFACTS),
            "artifact inventory differs from v1")
    for name, expected in sorted(artifacts.items()):
        require(bool(SHA256.fullmatch(expected)),
                f"invalid artifact digest: {name}")

    require(exact(contract.get("platform"), EXPECTED_PLATFORM),
            "platform observations differ from v1")
    require(exact(contract.get("milestones"), EXPECTED_MILESTONES),
            "milestone observations differ from v1")

    performance = contract.get("performance", {})
    runs = performance.get("runs")
    require(exact(runs, EXPECTED_RUNS),
            "performance observations differ from v1")
    ids = set()
    for run in runs:
        run_id = run.get("id")
        require(isinstance(run_id, str) and run_id not in ids,
                "duplicate or invalid run ID")
        ids.add(run_id)
        samples = run.get("fps")
        require(isinstance(samples, list) and len(samples) >= 2,
                f"insufficient FPS samples: {run_id}")
        require(all(type(value) is Decimal and value > 0
                    for value in samples), f"invalid FPS sample: {run_id}")
        observed = sum(samples, Decimal(0)) / Decimal(len(samples))
        require(observed == run.get("mean_fps"),
                f"mean mismatch: {run_id}")

    requested = {run["id"]: run["requested_sync"] for run in runs}
    actual = {run["id"]: run["actual_sync"] for run in runs}
    require(set(requested.values()) == {"server", "esync"},
            "A/B requests are incomplete")
    require(set(actual.values()) == {"server"},
            "contract must not claim an unobserved sync path")
    require(performance.get("esync_comparison_valid") is False,
            "ESYNC comparison must remain invalid")
    require(set(performance) == {
        "workload", "runs", "esync_comparison_valid", "reason"},
        "performance fields differ from v1")
    require(performance.get("workload") ==
            "Quake II RTX 1.8.1 demo1, one bounce, ray queries, FP16, no DRS, vsync off",
            "workload description differs from v1")
    require(performance.get("reason") ==
            "The installed Proton/Wine has no ESYNC path; both runs used server-side synchronization.",
            "synchronization conclusion differs from v1")

    evidence = contract.get("evidence")
    require(exact(evidence, EXPECTED_EVIDENCE),
            "evidence inventory differs from v1")
    for name, expected in sorted(evidence.items()):
        require(bool(SHA256.fullmatch(expected)),
                f"invalid evidence digest: {name}")

    require(exact(contract.get("limitations"), EXPECTED_LIMITATIONS),
            "qualification limitations differ from v1")
    require(exact(contract.get("recovery_obligations"), EXPECTED_RECOVERY),
            "recovery obligations differ from v1")


def evidence_snapshot_seal(snapshots: list[tuple[str, int, dict]]) -> str:
    """Bind the exact stable bytes captured from both evidence archives."""
    hasher = hashlib.sha256()
    ordered = sorted(
        snapshots,
        key=lambda item: (item[0], item[2]["relative"].as_posix()))
    for archive, _, snapshot in ordered:
        fields = (
            archive, snapshot["relative"].as_posix(),
            str(len(snapshot["content"])), snapshot["expected"])
        hasher.update("\0".join(fields).encode("utf-8"))
        hasher.update(b"\0")
        hasher.update(snapshot["content"])
        hasher.update(b"\0")
    return hasher.hexdigest()


def verify_external(q2rtx_dir: Path,
                    sync_dir: Path) -> tuple[int, int, str]:
    q2_fd = None
    sync_fd = None
    snapshots = []
    try:
        q2rtx_dir, q2_fd, q2_identity = open_checked_directory(
            q2rtx_dir, "Q2RTX evidence root")
        sync_dir, sync_fd, sync_identity = open_checked_directory(
            sync_dir, "synchronization evidence root")
        q2_manifest = snapshot_relative_file(
            q2_fd, Path("EVIDENCE.sha256"), "Q2RTX evidence manifest",
            EXPECTED_EVIDENCE["q2rtx_evidence_manifest_sha256"])
        snapshots.append(("q2rtx", q2_fd, q2_manifest))
        sync_manifest = snapshot_relative_file(
            sync_fd, Path("EVIDENCE.sha256"),
            "synchronization evidence manifest",
            EXPECTED_EVIDENCE["sync_evidence_manifest_sha256"])
        snapshots.append(("synchronization", sync_fd, sync_manifest))
        q2_inventory = manifest_inventory(
            q2_manifest["content"], Q2_MANIFEST_PREFIX)
        sync_inventory = manifest_inventory(sync_manifest["content"])
        # Keep every stable double-read payload snapshot in memory until both
        # archives are fully acquired.  The decision and combined seal refer
        # to those exact captured bytes, not a later mutable-directory read.
        for root_fd, inventory, archive in (
                (q2_fd, q2_inventory, "Q2RTX"),
                (sync_fd, sync_inventory, "synchronization")):
            for name, relative, expected in inventory:
                snapshots.append((archive, root_fd, snapshot_relative_file(
                    root_fd, relative, f"{archive} evidence file {name}",
                    expected)))
        # From here onward the decision is about these captured immutable
        # bytes, not a mutable directory after this process returns.  Every
        # source object was read twice with unchanged metadata and matched its
        # pinned digest.  A combined seal makes that precise and avoids an
        # impossible "last mutable file read" race between the two archives.
        snapshot_seal = evidence_snapshot_seal(snapshots)
        require_directory_identity(
            q2rtx_dir, q2_identity, "Q2RTX evidence root")
        require_directory_identity(
            sync_dir, sync_identity, "synchronization evidence root")
        return len(q2_inventory), len(sync_inventory), snapshot_seal
    finally:
        for _, _, snapshot in snapshots:
            os.close(snapshot["fd"])
        if q2_fd is not None:
            os.close(q2_fd)
        if sync_fd is not None:
            os.close(sync_fd)


def main() -> int:
    parser = argparse.ArgumentParser()
    default_repo = Path(__file__).resolve().parents[2]
    parser.add_argument("--repo", type=Path, default=default_repo)
    parser.add_argument(
        "--contract", type=Path,
        default=default_repo / ".smartos-integration/exec09/qualification-v1.json")
    parser.add_argument("--q2rtx-evidence-dir", type=Path)
    parser.add_argument("--sync-evidence-dir", type=Path)
    args = parser.parse_args()
    try:
        contract = loads_strict(
            read_unlinked_file(args.contract, "qualification contract")
            .decode("utf-8", errors="strict"))
        verify(args.repo.resolve(), contract)
        require((args.q2rtx_evidence_dir is None) ==
                (args.sync_evidence_dir is None),
                "both external evidence directories are required")
        if args.q2rtx_evidence_dir is not None:
            q2_count, sync_count, snapshot_seal = verify_external(
                args.q2rtx_evidence_dir,
                args.sync_evidence_dir)
    except (OSError, ValueError, subprocess.CalledProcessError,
            VerificationError) as error:
        print(f"EXEC09_QUALIFICATION_HOLD: {error}", file=sys.stderr)
        return 1
    if args.q2rtx_evidence_dir is None:
        print("EXEC09_CONTRACT_PASS evidence=UNVERIFIED")
    else:
        print("EXEC09_EVIDENCE_SNAPSHOT_PASS "
              f"q2rtx_entries={q2_count} sync_entries={sync_count} "
              f"snapshot_sha256={snapshot_seal}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
