#!/usr/bin/env python3
"""Adversarial tests for the complete task writable-descriptor census."""

import importlib.util
import os
from pathlib import Path
import tempfile
import unittest


MODULE_PATH = Path(__file__).with_name("check_log_writers.py")
SPEC = importlib.util.spec_from_file_location("check_log_writers", MODULE_PATH)
CENSUS = importlib.util.module_from_spec(SPEC)
assert SPEC.loader is not None
SPEC.loader.exec_module(CENSUS)


class WriterCensus(unittest.TestCase):
    def make_table(self, table: Path, *, fd: int, target: Path,
                   flags: str | None = "0100002") -> None:
        (table / "fd").mkdir(parents=True)
        (table / "fdinfo").mkdir()
        (table / "fd" / str(fd)).symlink_to(target)
        if flags is not None:
            (table / "fdinfo" / str(fd)).write_text(
                f"pos:\t0\nflags:\t{flags}\n", encoding="ascii")

    def make_descriptor(self, root: Path, *, pid: int, tid: int, fd: int,
                        target: Path, flags: str | None = "0100002") -> None:
        process = root / str(pid)
        self.make_table(process, fd=fd, target=target, flags=flags)
        self.make_table(process / "task" / str(tid), fd=fd,
                        target=target, flags=flags)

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
            self.assertEqual(writers, [
                "pid=100 table=100/process fd=7",
                "pid=100 table=100/task/101 fd=7",
            ])

    def test_missing_matching_fdinfo_fails_closed(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            target = root / "log"
            target.write_bytes(b"evidence")
            self.make_descriptor(root, pid=100, tid=100, fd=7,
                                 target=target)
            (root / "100" / "task" / "100" / "fdinfo" / "7").unlink()
            metadata = target.stat()
            with self.assertRaisesRegex(
                    CENSUS.CensusError, "incomplete descriptor/fdinfo"):
                CENSUS.find_writers(
                    root, {(metadata.st_dev, metadata.st_ino)})

    def test_missing_task_descriptor_table_fails_closed(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            process = root / "100"
            (process / "fd").mkdir(parents=True)
            (process / "fdinfo").mkdir()
            (process / "task" / "101").mkdir(parents=True)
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

    def test_absent_and_empty_proc_roots_fail_closed(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            with self.assertRaisesRegex(CENSUS.CensusError, "empty process"):
                CENSUS.find_writers(root, {(1, 2)})
            with self.assertRaisesRegex(CENSUS.CensusError, "absent"):
                CENSUS.find_writers(root / "missing", {(1, 2)})

    def test_empty_task_inventory_fails_closed(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            process = root / "100"
            (process / "fd").mkdir(parents=True)
            (process / "fdinfo").mkdir()
            (process / "task").mkdir()
            with self.assertRaisesRegex(CENSUS.CensusError, "empty task"):
                CENSUS.find_writers(root, {(1, 2)})

    def test_missing_process_fd_and_fdinfo_fail_closed(self):
        for missing in ("fd", "fdinfo"):
            with self.subTest(missing=missing), tempfile.TemporaryDirectory() as temp:
                root = Path(temp)
                process = root / "100"
                (process / ("fdinfo" if missing == "fd" else "fd")).mkdir(
                    parents=True)
                task = process / "task" / "100"
                (task / "fd").mkdir(parents=True)
                (task / "fdinfo").mkdir()
                with self.assertRaisesRegex(CENSUS.CensusError, missing):
                    CENSUS.find_writers(root, {(1, 2)})

    def test_process_and_task_tables_are_independently_inspected(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            target = root / "log"
            other = root / "other"
            target.write_bytes(b"evidence")
            other.write_bytes(b"other")
            process = root / "100"
            self.make_table(process, fd=7, target=target)
            self.make_table(process / "task" / "101", fd=8, target=other)
            metadata = target.stat()
            self.assertEqual(CENSUS.find_writers(
                root, {(metadata.st_dev, metadata.st_ino)}),
                ["pid=100 table=100/process fd=7"])

    def test_scanner_excludes_its_own_transient_descriptors(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root / str(os.getpid())).symlink_to(
                "/proc/self", target_is_directory=True)
            self.assertEqual(CENSUS.find_writers(root, {(1, 2)}), [])

    def test_scanner_detects_its_own_inherited_writer(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            target = root / "log"
            target.write_bytes(b"evidence")
            descriptor = os.open(target, os.O_RDWR)
            try:
                (root / str(os.getpid())).symlink_to(
                    "/proc/self", target_is_directory=True)
                metadata = target.stat()
                writers = CENSUS.find_writers(
                    root, {(metadata.st_dev, metadata.st_ino)})
                self.assertTrue(any(
                    record.endswith(f"fd={descriptor}") for record in writers))
            finally:
                os.close(descriptor)


if __name__ == "__main__":
    unittest.main()
