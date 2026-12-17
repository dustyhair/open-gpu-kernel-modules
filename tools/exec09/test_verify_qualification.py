#!/usr/bin/env python3
"""Regression tests for the EXEC09 qualification verifier."""

from copy import deepcopy
import importlib.util
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest import mock


ROOT = Path(__file__).resolve().parents[2]
MODULE_PATH = Path(__file__).with_name("verify_qualification.py")
SPEC = importlib.util.spec_from_file_location("verify_qualification", MODULE_PATH)
VERIFY = importlib.util.module_from_spec(SPEC)
assert SPEC.loader is not None
SPEC.loader.exec_module(VERIFY)
CONTRACT = VERIFY.loads_strict((
    ROOT / ".smartos-integration/exec09/qualification-v1.json"
).read_text(encoding="utf-8"))


class QualificationVerifier(unittest.TestCase):
    def test_current_contract(self):
        VERIFY.verify(ROOT, deepcopy(CONTRACT))

    def test_source_drift_is_rejected(self):
        changed = deepcopy(CONTRACT)
        first = next(iter(changed["implementation"]["files"]))
        changed["implementation"]["files"][first] = "0" * 64
        with self.assertRaisesRegex(
                VERIFY.VerificationError, "inventory differs"):
            VERIFY.verify(ROOT, changed)

    def test_missing_source_pin_is_rejected(self):
        changed = deepcopy(CONTRACT)
        changed["implementation"]["files"].pop(next(iter(
            changed["implementation"]["files"])))
        with self.assertRaisesRegex(
                VERIFY.VerificationError, "inventory differs"):
            VERIFY.verify(ROOT, changed)

    def test_parent_commit_is_rejected(self):
        changed = deepcopy(CONTRACT)
        changed["implementation"]["commit"] = (
            "ef0169d823eb60762838e6058efaf47a28406f80")
        with self.assertRaisesRegex(
                VERIFY.VerificationError, "unexpected implementation commit"):
            VERIFY.verify(ROOT, changed)

    def test_false_esync_claim_is_rejected(self):
        changed = deepcopy(CONTRACT)
        changed["performance"]["runs"][1]["actual_sync"] = "esync"
        with self.assertRaisesRegex(
                VERIFY.VerificationError, "observations differ"):
            VERIFY.verify(ROOT, changed)

    def test_swapped_treatments_are_rejected(self):
        changed = deepcopy(CONTRACT)
        changed["performance"]["runs"].reverse()
        with self.assertRaisesRegex(
                VERIFY.VerificationError, "observations differ"):
            VERIFY.verify(ROOT, changed)

    def test_changed_mean_is_rejected(self):
        changed = deepcopy(CONTRACT)
        changed["performance"]["runs"][0]["mean_fps"] += 1
        with self.assertRaisesRegex(
                VERIFY.VerificationError, "observations differ"):
            VERIFY.verify(ROOT, changed)

    def test_decimal_precision_change_is_rejected(self):
        content = (
            ROOT / ".smartos-integration/exec09/qualification-v1.json"
        ).read_text(encoding="utf-8")
        changed = VERIFY.loads_strict(content.replace(
            "178.025024", "178.025024000000001", 1))
        with self.assertRaisesRegex(
                VERIFY.VerificationError, "observations differ"):
            VERIFY.verify(ROOT, changed)

    def test_invented_evidence_digest_is_rejected(self):
        changed = deepcopy(CONTRACT)
        changed["evidence"]["q2rtx_report_sha256"] = "f" * 64
        with self.assertRaisesRegex(
                VERIFY.VerificationError, "inventory differs"):
            VERIFY.verify(ROOT, changed)

    def test_false_source_binding_is_rejected(self):
        changed = deepcopy(CONTRACT)
        changed["implementation"]["live_module_source_binding"] = "PROVEN"
        with self.assertRaisesRegex(
                VERIFY.VerificationError, "binding limitation"):
            VERIFY.verify(ROOT, changed)

    def test_empty_recovery_obligations_are_rejected(self):
        changed = deepcopy(CONTRACT)
        changed["recovery_obligations"] = [""] * 8
        with self.assertRaisesRegex(
                VERIFY.VerificationError, "obligations differ"):
            VERIFY.verify(ROOT, changed)

    def test_empty_limitations_are_rejected(self):
        changed = deepcopy(CONTRACT)
        changed["limitations"] = [""] * 4
        with self.assertRaisesRegex(
                VERIFY.VerificationError, "limitations differ"):
            VERIFY.verify(ROOT, changed)

    def test_integer_milestones_are_rejected(self):
        changed = deepcopy(CONTRACT)
        changed["milestones"]["windows_x86_64_game"] = 1
        changed["milestones"]["nvidia_xid"] = 0
        with self.assertRaisesRegex(
                VERIFY.VerificationError, "milestone observations"):
            VERIFY.verify(ROOT, changed)

    def test_duplicate_json_keys_are_rejected(self):
        with self.assertRaisesRegex(
                VERIFY.VerificationError, "duplicate JSON key"):
            VERIFY.loads_strict('{"schema":"first","schema":"second"}')

    def test_nonfinite_json_constants_are_rejected(self):
        with self.assertRaisesRegex(
                VERIFY.VerificationError, "invalid JSON constant"):
            VERIFY.loads_strict('{"mean":NaN}')

    def test_external_manifest_rejects_symlink_payload(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            outside = root / "outside"
            outside.write_bytes(b"payload")
            evidence = root / "evidence"
            evidence.mkdir()
            (evidence / "payload").symlink_to(outside)
            expected = VERIFY.digest(outside)
            manifest = evidence / "SHA256SUMS"
            manifest.write_text(
                f"{expected}  payload\n", encoding="utf-8")
            with self.assertRaisesRegex(
                    VERIFY.VerificationError, "linked evidence"):
                VERIFY.verify_manifest(manifest, evidence)

    def test_external_manifest_rejects_symlink_parent(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            outside = root / "outside"
            outside.mkdir()
            payload = outside / "payload"
            payload.write_bytes(b"payload")
            evidence = root / "evidence"
            evidence.mkdir()
            (evidence / "nested").symlink_to(outside, target_is_directory=True)
            manifest = evidence / "SHA256SUMS"
            manifest.write_text(
                f"{VERIFY.digest(payload)}  nested/payload\n",
                encoding="utf-8")
            with self.assertRaisesRegex(
                    VERIFY.VerificationError, "linked evidence path"):
                VERIFY.verify_manifest(manifest, evidence)

    def test_external_manifest_rejects_fifo_without_blocking(self):
        with tempfile.TemporaryDirectory() as temp:
            evidence = Path(temp)
            fifo = evidence / "payload"
            os.mkfifo(fifo)
            root_fd = os.open(evidence, os.O_RDONLY | os.O_DIRECTORY)
            try:
                with self.assertRaisesRegex(
                        VERIFY.VerificationError, "not regular"):
                    VERIFY.read_relative_unlinked_file(
                        root_fd, Path("payload"), "evidence payload")
            finally:
                os.close(root_fd)

    def test_contract_rejects_special_file_without_blocking(self):
        with tempfile.TemporaryDirectory() as temp:
            fifo = Path(temp) / "contract.json"
            os.mkfifo(fifo)
            for contract in (fifo, Path("/dev/null")):
                result = subprocess.run(
                    [sys.executable, str(MODULE_PATH),
                     "--repo", str(ROOT), "--contract", str(contract)],
                    text=True, capture_output=True, timeout=2, check=False)
                with self.subTest(contract=contract):
                    self.assertNotEqual(result.returncode, 0)
                    self.assertIn("not regular", result.stderr)

    def test_checked_directory_rejects_symlink_root(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            actual = root / "actual"
            actual.mkdir()
            linked = root / "linked"
            linked.symlink_to(actual, target_is_directory=True)
            with self.assertRaisesRegex(
                    VERIFY.VerificationError, "contains a symlink"):
                VERIFY.checked_directory(linked, "evidence root")

    def test_checked_directory_rejects_parent_traversal(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root / "A" / "q").mkdir(parents=True)
            (root / "B" / "child").mkdir(parents=True)
            (root / "B" / "q").mkdir()
            (root / "A" / "link").symlink_to(
                root / "B" / "child", target_is_directory=True)
            ambiguous = root / "A" / "link" / ".." / "q"
            with self.assertRaisesRegex(
                    VERIFY.VerificationError, "contains a symlink"):
                VERIFY.checked_directory(ambiguous, "evidence root")

    def test_checked_directory_rejects_clean_parent_traversal(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root / "A" / "tmp").mkdir(parents=True)
            (root / "A" / "q").mkdir()
            ambiguous = root / "A" / "tmp" / ".." / "q"
            with self.assertRaisesRegex(
                    VERIFY.VerificationError, "parent traversal"):
                VERIFY.checked_directory(ambiguous, "evidence root")

    def test_checked_directory_rejects_invalid_parent_components(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            report = root / "REPORT.md"
            report.write_text("report", encoding="utf-8")
            for invalid in (report / "..", root / "missing" / ".."):
                with self.subTest(invalid=invalid), self.assertRaisesRegex(
                        VERIFY.VerificationError, "not a directory"):
                    VERIFY.checked_directory(invalid, "evidence root")

    def test_directory_identity_rejects_runtime_replacement(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            evidence = root / "evidence"
            evidence.mkdir()
            checked, descriptor, identity = VERIFY.open_checked_directory(
                evidence, "evidence root")
            moved = root / "moved"
            evidence.rename(moved)
            evidence.symlink_to(moved, target_is_directory=True)
            try:
                with self.assertRaisesRegex(
                        VERIFY.VerificationError,
                        "replaced|contains a symlink"):
                    VERIFY.require_directory_identity(
                        checked, identity, "evidence root")
            finally:
                import os
                os.close(descriptor)

    def test_manifest_content_is_a_single_snapshot(self):
        with tempfile.TemporaryDirectory() as temp:
            evidence = Path(temp)
            payload = evidence / "payload"
            payload.write_bytes(b"payload")
            manifest = evidence / "SHA256SUMS"
            original = (
                f"{VERIFY.digest(payload)}  payload\n".encode("utf-8"))
            manifest.write_bytes(original)
            payload.unlink()
            manifest.write_bytes(b"")
            with self.assertRaisesRegex(
                    VERIFY.VerificationError, "missing"):
                VERIFY.verify_manifest(
                    manifest, evidence, content=original)

    def test_open_snapshot_rejects_late_payload_change(self):
        import os
        with tempfile.TemporaryDirectory() as temp:
            evidence = Path(temp)
            payload = evidence / "payload"
            payload.write_bytes(b"original")
            root_fd = os.open(evidence, os.O_RDONLY | os.O_DIRECTORY)
            snapshot = VERIFY.snapshot_relative_file(
                root_fd, Path("payload"), "payload",
                VERIFY.digest(payload))
            try:
                payload.write_bytes(b"changed!")
                with self.assertRaisesRegex(
                        VERIFY.VerificationError, "changed|metadata"):
                    VERIFY.verify_file_snapshot(root_fd, snapshot)
            finally:
                os.close(snapshot["fd"])
                os.close(root_fd)

    def test_open_snapshot_rejects_hardlink_after_descriptor_admission(self):
        import os
        with tempfile.TemporaryDirectory() as temp:
            evidence = Path(temp)
            payload = evidence / "payload"
            payload.write_bytes(b"original")
            root_fd = os.open(evidence, os.O_RDONLY | os.O_DIRECTORY)
            original_open = VERIFY.open_relative_unlinked_file

            def add_link_after_open(*args, **kwargs):
                descriptor = original_open(*args, **kwargs)
                (evidence / "late-link").hardlink_to(payload)
                return descriptor

            try:
                with mock.patch.object(
                        VERIFY, "open_relative_unlinked_file",
                        side_effect=add_link_after_open), \
                        self.assertRaisesRegex(
                            VERIFY.VerificationError, "multiply linked"):
                    VERIFY.snapshot_relative_file(
                        root_fd, Path("payload"), "payload",
                        VERIFY.digest(payload))
            finally:
                os.close(root_fd)

    def test_open_snapshot_rejects_path_replacement(self):
        import os
        with tempfile.TemporaryDirectory() as temp:
            evidence = Path(temp)
            payload = evidence / "payload"
            payload.write_bytes(b"original")
            root_fd = os.open(evidence, os.O_RDONLY | os.O_DIRECTORY)
            snapshot = VERIFY.snapshot_relative_file(
                root_fd, Path("payload"), "payload",
                VERIFY.digest(payload))
            try:
                payload.rename(evidence / "old")
                payload.write_bytes(b"original")
                with self.assertRaisesRegex(
                        VERIFY.VerificationError, "path changed|metadata"):
                    VERIFY.verify_file_snapshot(root_fd, snapshot)
            finally:
                os.close(snapshot["fd"])
                os.close(root_fd)


if __name__ == "__main__":
    unittest.main()
