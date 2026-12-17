#!/usr/bin/env python3
"""Adversarial tests for workload snapshot symlink validation."""

import importlib.util
import os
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
            self.assertFalse((root / "alias").is_symlink())
            self.assertEqual((root / "alias").read_bytes(), b"input")

    def test_dangling_link_after_valid_link_is_rejected(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root / "target").write_bytes(b"input")
            (root / "00-valid").symlink_to("target")
            (root / "99-future-console").symlink_to("baseq2/logs/console.log")
            with self.assertRaisesRegex(SNAPSHOT.SnapshotError, "dangling"):
                SNAPSHOT.validate_root(root)

    def test_alias_retargeted_after_validation_is_rejected(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            game = root / "q2rtx.exe"
            game.write_bytes(b"game")
            alias = root / "alias"
            alias.symlink_to(game)
            SNAPSHOT.validate_root(root)
            self.assertFalse(alias.is_symlink())
            logs = root / "baseq2" / "logs"
            logs.mkdir(parents=True)
            console = logs / "console.log"
            console.write_bytes(b"log")
            alias.unlink()
            alias.symlink_to(console)
            with self.assertRaisesRegex(
                    SNAPSHOT.SnapshotError, "workload logs"):
                SNAPSHOT.validate_root(root, materialize=False)

    def test_alias_through_future_console_becomes_independent_copy(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            game = root / "q2rtx.exe"
            game.write_bytes(b"pinned game")
            logs = root / "baseq2" / "logs"
            logs.mkdir(parents=True)
            console = logs / "console.log"
            console.symlink_to("../../q2rtx.exe")
            alias = root / "alias"
            alias.symlink_to("baseq2/logs/console.log")
            SNAPSHOT.validate_root(root)
            self.assertFalse(alias.is_symlink())
            self.assertEqual(alias.read_bytes(), b"pinned game")
            console.unlink()
            console.write_bytes(b"writable workload log")
            self.assertEqual(alias.read_bytes(), b"pinned game")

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

    def test_ancestor_directory_alias_is_rejected(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root / "alias").symlink_to(root)
            with self.assertRaisesRegex(
                    SNAPSHOT.SnapshotError, "targets an ancestor"):
                SNAPSHOT.validate_root(root)

    def test_symlink_root_is_rejected(self):
        with tempfile.TemporaryDirectory() as temp:
            base = Path(temp)
            actual = base / "actual"
            actual.mkdir()
            linked = base / "linked"
            linked.symlink_to(actual, target_is_directory=True)
            with self.assertRaisesRegex(
                    SNAPSHOT.SnapshotError, "not a directory"):
                SNAPSHOT.validate_root(linked)

    def test_hardlink_is_materialized_as_independent_input(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            original = root / "original"
            alias = root / "alias"
            original.write_bytes(b"input")
            os.link(original, alias)
            SNAPSHOT.validate_root(root)
            self.assertEqual(original.read_bytes(), alias.read_bytes())
            self.assertNotEqual(original.stat().st_ino, alias.stat().st_ino)
            self.assertEqual(original.stat().st_nlink, 1)
            self.assertEqual(alias.stat().st_nlink, 1)

    def test_existing_materializing_name_is_not_reused(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            target = root / "target"
            alias = root / "alias"
            existing = root / "alias.materializing"
            target.write_bytes(b"input")
            existing.write_bytes(b"preserve")
            alias.symlink_to(target.name)
            SNAPSHOT.validate_root(root)
            self.assertEqual(alias.read_bytes(), b"input")
            self.assertEqual(existing.read_bytes(), b"preserve")

    def test_exact_runtime_fifo_can_be_allowed(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            logs = root / "baseq2" / "logs"
            logs.mkdir(parents=True)
            console = logs / "console.log"
            os.mkfifo(console)
            SNAPSHOT.validate_root(
                root, materialize=False,
                allowed_fifos={Path("baseq2/logs/console.log")})

    def test_unlisted_runtime_fifo_is_rejected(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            logs = root / "baseq2" / "logs"
            logs.mkdir(parents=True)
            os.mkfifo(logs / "other.pipe")
            with self.assertRaisesRegex(SNAPSHOT.SnapshotError,
                                        "special input object"):
                SNAPSHOT.validate_root(
                    root, materialize=False,
                    allowed_fifos={Path("baseq2/logs/console.log")})

    def test_allowed_fifo_path_must_be_a_fifo(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            logs = root / "baseq2" / "logs"
            logs.mkdir(parents=True)
            (logs / "console.log").write_bytes(b"")
            with self.assertRaisesRegex(SNAPSHOT.SnapshotError,
                                        "is not a FIFO"):
                SNAPSHOT.validate_root(
                    root, materialize=False,
                    allowed_fifos={Path("baseq2/logs/console.log")})

    def test_allowed_fifo_must_not_be_hardlinked(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            logs = root / "baseq2" / "logs"
            logs.mkdir(parents=True)
            console = logs / "console.log"
            os.mkfifo(console)
            os.link(console, root / "fifo-alias")
            with self.assertRaisesRegex(SNAPSHOT.SnapshotError,
                                        "multiply linked"):
                SNAPSHOT.validate_root(
                    root, materialize=False,
                    allowed_fifos={Path("baseq2/logs/console.log")})

    def test_allowed_fifo_must_exist_in_exact_root(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root / "baseq2" / "logs").mkdir(parents=True)
            with self.assertRaisesRegex(SNAPSHOT.SnapshotError,
                                        "allowed FIFO is absent"):
                SNAPSHOT.validate_root(
                    root, materialize=False,
                    allowed_fifos={Path("baseq2/logs/console.log")})


if __name__ == "__main__":
    unittest.main()
