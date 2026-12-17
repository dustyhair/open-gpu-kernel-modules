#!/usr/bin/env python3
"""Adversarial tests for the complete task writable-descriptor census."""

import importlib.util
from pathlib import Path
import tempfile
import unittest


MODULE_PATH = Path(__file__).with_name("check_log_writers.py")
SPEC = importlib.util.spec_from_file_location("check_log_writers", MODULE_PATH)
CENSUS = importlib.util.module_from_spec(SPEC)
assert SPEC.loader is not None
SPEC.loader.exec_module(CENSUS)


class WriterCensus(unittest.TestCase):
    def make_descriptor(self, root: Path, *, pid: int, tid: int, fd: int,
                        target: Path, flags: str | None = "0100002") -> None:
        task = root / str(pid) / "task" / str(tid)
        (task / "fd").mkdir(parents=True)
        (task / "fdinfo").mkdir()
        (task / "fd" / str(fd)).symlink_to(target)
        if flags is not None:
            (task / "fdinfo" / str(fd)).write_text(
                f"pos:\t0\nflags:\t{flags}\n", encoding="ascii")

    def test_writer_in_nonleader_task_is_rejected(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            target = root / "log"
            target.write_bytes(b"evidence")
            self.make_descriptor(
                root, pid=100, tid=101, fd=7, target=target)
            metadata = target.stat()
            writers = CENSUS.find_writers(
                root, {(metadata.st_dev, metadata.st_ino)})
            self.assertEqual(writers, ["pid=100 tid=101 fd=7"])

    def test_missing_matching_fdinfo_fails_closed(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            target = root / "log"
            target.write_bytes(b"evidence")
            self.make_descriptor(
                root, pid=100, tid=100, fd=7, target=target, flags=None)
            metadata = target.stat()
            with self.assertRaisesRegex(
                    CENSUS.CensusError, "cannot inspect matching"):
                CENSUS.find_writers(
                    root, {(metadata.st_dev, metadata.st_ino)})

    def test_missing_task_descriptor_table_fails_closed(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            task = root / "100" / "task" / "101"
            task.mkdir(parents=True)
            with self.assertRaisesRegex(
                    CENSUS.CensusError, "descriptor table"):
                CENSUS.find_writers(root, {(1, 2)})

    def test_read_only_descriptor_is_accepted(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            target = root / "log"
            target.write_bytes(b"evidence")
            self.make_descriptor(
                root, pid=100, tid=100, fd=7, target=target,
                flags="0100000")
            metadata = target.stat()
            self.assertEqual(
                CENSUS.find_writers(
                    root, {(metadata.st_dev, metadata.st_ino)}), [])


if __name__ == "__main__":
    unittest.main()
