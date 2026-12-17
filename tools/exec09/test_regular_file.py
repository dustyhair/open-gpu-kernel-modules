#!/usr/bin/env python3
"""Adversarial tests for nonblocking EXEC09 regular-file capture."""

import importlib.util
import os
from pathlib import Path
import tempfile
import unittest


MODULE_PATH = Path(__file__).with_name("regular_file.py")
SPEC = importlib.util.spec_from_file_location("regular_file", MODULE_PATH)
REGULAR = importlib.util.module_from_spec(SPEC)
assert SPEC.loader is not None
SPEC.loader.exec_module(REGULAR)


class RegularFiles(unittest.TestCase):
    def test_fifo_is_rejected_without_blocking(self):
        with tempfile.TemporaryDirectory() as temp:
            fifo = Path(temp) / "input"
            os.mkfifo(fifo)
            with self.assertRaisesRegex(REGULAR.RegularFileError,
                                        "not a regular file"):
                REGULAR.read_regular(fifo, "input")

    def test_hardlink_is_rejected(self):
        with tempfile.TemporaryDirectory() as temp:
            first = Path(temp) / "first"
            second = Path(temp) / "second"
            first.write_bytes(b"evidence")
            second.hardlink_to(first)
            with self.assertRaisesRegex(REGULAR.RegularFileError,
                                        "multiply linked"):
                REGULAR.read_regular(first, "input")

    def test_missing_manifest_payload_is_rejected(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            payload = root / "payload"
            payload.write_bytes(b"evidence")
            manifest = root / "manifest"
            manifest.write_text(
                f"{REGULAR.digest_regular(payload, 'payload')}  payload\n",
                encoding="utf-8")
            payload.unlink()
            with self.assertRaisesRegex(REGULAR.RegularFileError,
                                        "cannot open"):
                REGULAR.verify_manifest(root, manifest)

    def test_changed_published_payload_is_rejected(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            payload = root / "payload"
            payload.write_bytes(b"accepted")
            manifest = root / "manifest"
            manifest.write_text(
                f"{REGULAR.digest_regular(payload, 'payload')}  payload\n",
                encoding="utf-8")
            payload.write_bytes(b"faulted!")
            with self.assertRaisesRegex(REGULAR.RegularFileError,
                                        "published evidence differs"):
                REGULAR.verify_manifest(root, manifest)

    def test_fifo_replacing_published_payload_is_rejected_without_blocking(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            payload = root / "payload"
            payload.write_bytes(b"accepted")
            manifest = root / "manifest"
            manifest.write_text(
                f"{REGULAR.digest_regular(payload, 'payload')}  payload\n",
                encoding="utf-8")
            payload.unlink()
            os.mkfifo(payload)
            with self.assertRaisesRegex(REGULAR.RegularFileError,
                                        "not a regular file"):
                REGULAR.verify_manifest(root, manifest)

    def test_manifest_binds_expected_capture_digest(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            payload = root / "payload"
            payload.write_bytes(b"fault")
            expected = REGULAR.digest_regular(payload, "payload")
            payload.write_bytes(b"clean")
            with self.assertRaisesRegex(REGULAR.RegularFileError,
                                        "digest differs"):
                REGULAR.build_manifest(
                    root, set(), {"payload": expected})


if __name__ == "__main__":
    unittest.main()
