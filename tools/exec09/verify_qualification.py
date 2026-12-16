#!/usr/bin/env python3
"""Fail-closed verifier for the checked-in EXEC09 qualification contract."""

from __future__ import annotations

import argparse
import hashlib
import json
import math
from pathlib import Path
import re
import subprocess
import sys


SHA256 = re.compile(r"[0-9a-f]{64}")
SCHEMA = "exec09-live-qualification/v1"
EXPECTED_COMMIT = "7ceeaacfa4240557cd875b9f223761a920603c47"
EXPECTED_SOURCE_FILES = {
    "kernel-illumos/nvidia/nvidia_dma.c":
        "177156efd33c337869c0f5874b0a19015ff5a03399153f99b4f75c5e00a74ede",
    "kernel-illumos/nvidia/nvidia_dma_abort_impl.h":
        "1670601219876b6e61e64dc2520f4770294388a039c16f0f8a5a817c03bdee58",
    "kernel-illumos/tests/dma/test_vmm_four_page_wc.py":
        "81c643d6013c5b4bb40e556e4f4947f7df1915cbb5c2b2c465177adde16cdf60",
    "src/nvidia/src/kernel/gpu/mem_mgr/arch/maxwell/virt_mem_allocator_gm107.c":
        "b4dff0335828083ceccf21014ca907dda1d752fd55d8aa3070a0b2578c7867a0",
    "src/nvidia/src/kernel/mem_mgr/virtual_mem.c":
        "a242a128ab779c749778d39373a63dabe2a4c19a22f13d93e31147edb77ab180",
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
        "nofile": 65536, "fps": [178.025024, 173.207031],
        "mean_fps": 175.6160275,
    },
    {
        "id": "05-B", "requested_sync": "esync", "actual_sync": "server",
        "nofile": 524288, "fps": [175.824158, 175.582977],
        "mean_fps": 175.7035675,
    },
]
Q2_MANIFEST_PREFIX = (
    "open615-integration/steam-proton-20261213/"
    "exec09-proton-q2rtx-live-20261216/")


class VerificationError(RuntimeError):
    pass


def require(condition: bool, message: str) -> None:
    if not condition:
        raise VerificationError(message)


def digest(path: Path) -> str:
    hasher = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            hasher.update(chunk)
    return hasher.hexdigest()


def committed_digest(repo: Path, commit: str, relative: str) -> str:
    content = subprocess.run(
        ["git", "show", f"{commit}:{relative}"], cwd=repo, check=True,
        stdout=subprocess.PIPE, stderr=subprocess.PIPE).stdout
    return hashlib.sha256(content).hexdigest()


def verify_manifest(manifest: Path, base: Path, prefix: str = "") -> int:
    seen = set()
    count = 0
    for number, line in enumerate(
            manifest.read_text(encoding="utf-8").splitlines(), 1):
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
        path = base / relative
        require(path.is_file(), f"missing evidence file: {name}")
        require(digest(path) == expected, f"evidence drift: {name}")
        count += 1
    require(count > 0, "empty evidence manifest")
    return count


def verify(repo: Path, contract: dict) -> None:
    require(contract.get("schema") == SCHEMA, "unknown schema")
    require(contract.get("decision") ==
            "OBSERVED_PASS_SOURCE_BINDING_UNPROVEN",
            "unexpected decision")

    implementation = contract.get("implementation")
    require(isinstance(implementation, dict), "missing implementation")
    commit = implementation.get("commit", "")
    require(commit == EXPECTED_COMMIT, "unexpected implementation commit")
    subprocess.run(
        ["git", "cat-file", "-e", f"{commit}^{{commit}}"],
        cwd=repo, check=True, stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL)

    files = implementation.get("files")
    require(files == EXPECTED_SOURCE_FILES,
            "implementation inventory differs from v1")
    for relative, expected in sorted(files.items()):
        require(bool(SHA256.fullmatch(expected)),
                f"invalid source digest: {relative}")
        path = repo / relative
        require(path.is_file(), f"missing source file: {relative}")
        require(digest(path) == expected, f"source drift: {relative}")
        require(committed_digest(repo, commit, relative) == expected,
                f"committed source drift: {relative}")

    artifacts = contract.get("artifacts")
    require(artifacts == EXPECTED_ARTIFACTS,
            "artifact inventory differs from v1")
    for name, expected in sorted(artifacts.items()):
        require(bool(SHA256.fullmatch(expected)),
                f"invalid artifact digest: {name}")

    milestones = contract.get("milestones", {})
    for name in (
            "windows_x86_64_game", "proton_11", "vulkan_ray_query",
            "fp16", "q2rtx_demo1_outer_base",
            "manual_zombie_reconciliation", "recovery_completed"):
        require(milestones.get(name) is True, f"missing milestone: {name}")
    require(milestones.get("nvidia_xid") is False,
            "NVIDIA Xid must be absent")
    require(milestones.get("vulkan_device_loss") is False,
            "device loss must be absent")

    performance = contract.get("performance", {})
    runs = performance.get("runs")
    require(runs == EXPECTED_RUNS, "performance observations differ from v1")
    ids = set()
    for run in runs:
        run_id = run.get("id")
        require(isinstance(run_id, str) and run_id not in ids,
                "duplicate or invalid run ID")
        ids.add(run_id)
        samples = run.get("fps")
        require(isinstance(samples, list) and len(samples) >= 2,
                f"insufficient FPS samples: {run_id}")
        require(all(isinstance(value, (int, float)) and value > 0
                    for value in samples), f"invalid FPS sample: {run_id}")
        observed = math.fsum(samples) / len(samples)
        require(math.isclose(observed, run.get("mean_fps", -1),
                             rel_tol=0, abs_tol=1e-6),
                f"mean mismatch: {run_id}")

    requested = {run["id"]: run["requested_sync"] for run in runs}
    actual = {run["id"]: run["actual_sync"] for run in runs}
    require(set(requested.values()) == {"server", "esync"},
            "A/B requests are incomplete")
    require(set(actual.values()) == {"server"},
            "contract must not claim an unobserved sync path")
    require(performance.get("esync_comparison_valid") is False,
            "ESYNC comparison must remain invalid")

    evidence = contract.get("evidence")
    require(evidence == EXPECTED_EVIDENCE,
            "evidence inventory differs from v1")
    for name, expected in sorted(evidence.items()):
        require(bool(SHA256.fullmatch(expected)),
                f"invalid evidence digest: {name}")

    limitations = contract.get("limitations")
    require(isinstance(limitations, list) and len(limitations) >= 4,
            "qualification limitations are incomplete")
    recovery = contract.get("recovery_obligations")
    require(isinstance(recovery, list) and len(recovery) == 6,
            "recovery obligations are incomplete")


def verify_external(q2rtx_dir: Path, sync_dir: Path) -> tuple[int, int]:
    q2_manifest = q2rtx_dir / "EVIDENCE.sha256"
    sync_manifest = sync_dir / "EVIDENCE.sha256"
    require(digest(q2_manifest) ==
            EXPECTED_EVIDENCE["q2rtx_evidence_manifest_sha256"],
            "Q2RTX evidence manifest drift")
    require(digest(sync_manifest) ==
            EXPECTED_EVIDENCE["sync_evidence_manifest_sha256"],
            "synchronization evidence manifest drift")
    q2_count = verify_manifest(q2_manifest, q2rtx_dir, Q2_MANIFEST_PREFIX)
    sync_count = verify_manifest(sync_manifest, sync_dir)
    return q2_count, sync_count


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
        contract = json.loads(args.contract.read_text(encoding="utf-8"))
        verify(args.repo.resolve(), contract)
        require((args.q2rtx_evidence_dir is None) ==
                (args.sync_evidence_dir is None),
                "both external evidence directories are required")
        if args.q2rtx_evidence_dir is not None:
            q2_count, sync_count = verify_external(
                args.q2rtx_evidence_dir.resolve(),
                args.sync_evidence_dir.resolve())
    except (OSError, ValueError, subprocess.CalledProcessError,
            VerificationError) as error:
        print(f"EXEC09_QUALIFICATION_HOLD: {error}", file=sys.stderr)
        return 1
    if args.q2rtx_evidence_dir is None:
        print("EXEC09_CONTRACT_PASS evidence=UNVERIFIED")
    else:
        print("EXEC09_EVIDENCE_PASS "
              f"q2rtx_entries={q2_count} sync_entries={sync_count}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
