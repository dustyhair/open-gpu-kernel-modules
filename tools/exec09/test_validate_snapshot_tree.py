#!/usr/bin/env python3
"""Adversarial tests for workload snapshot symlink validation."""

import importlib.util
from pathlib import Path
import tempfile
import unittest


MODULE_PATH = Path(__file__).with_name("validate_snapshot_tree.py")
SPEC = importlib.util.spec_from_file_location("validate_snapshot_tree", MODULE_PATH)
SNAPSHOT = importlib.util.module_from_spec(SPEC)
assert SPEC.loader is not None
SPEC.loader.exec_module(SNAPSHOT)


class SnapshotTree(unittest.TestCase):
    def test_valid_relative_link_is_accepted(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root / "target").write_bytes(b"input")
            (root / "alias").symlink_to("target")
            SNAPSHOT.validate_root(root)

    def test_dangling_link_after_valid_link_is_rejected(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root / "target").write_bytes(b"input")
            (root / "00-valid").symlink_to("target")
            (root / "99-future-console").symlink_to("baseq2/logs/console.log")
            with self.assertRaisesRegex(SNAPSHOT.SnapshotError, "dangling"):
                SNAPSHOT.validate_root(root)

    def test_missing_external_target_is_rejected(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp) / "root"
            root.mkdir()
            (root / "missing").symlink_to(Path(temp) / "outside-missing")
            with self.assertRaisesRegex(SNAPSHOT.SnapshotError, "dangling"):
                SNAPSHOT.validate_root(root)

    def test_existing_external_target_is_rejected(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp) / "root"
            root.mkdir()
            outside = Path(temp) / "outside"
            outside.write_bytes(b"input")
            (root / "external").symlink_to(outside)
            with self.assertRaisesRegex(SNAPSHOT.SnapshotError, "escaping"):
                SNAPSHOT.validate_root(root)

    def test_log_alias_is_rejected(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            logs = root / "baseq2" / "logs"
            logs.mkdir(parents=True)
            (logs / "console.log").write_bytes(b"")
            (root / "alias").symlink_to(logs / "console.log")
            with self.assertRaisesRegex(
                    SNAPSHOT.SnapshotError, "workload logs"):
                SNAPSHOT.validate_root(root)


if __name__ == "__main__":
    unittest.main()
