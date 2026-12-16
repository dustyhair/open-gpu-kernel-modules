#!/usr/bin/env python3
"""Regression tests for the EXEC09 qualification verifier."""

from copy import deepcopy
import importlib.util
import json
from pathlib import Path
import unittest


ROOT = Path(__file__).resolve().parents[2]
MODULE_PATH = Path(__file__).with_name("verify_qualification.py")
SPEC = importlib.util.spec_from_file_location("verify_qualification", MODULE_PATH)
VERIFY = importlib.util.module_from_spec(SPEC)
assert SPEC.loader is not None
SPEC.loader.exec_module(VERIFY)
CONTRACT = json.loads((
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
            "6b64162ed094cb72847d7687b9c74362437240b1")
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

    def test_invented_evidence_digest_is_rejected(self):
        changed = deepcopy(CONTRACT)
        changed["evidence"]["q2rtx_report_sha256"] = "f" * 64
        with self.assertRaisesRegex(
                VERIFY.VerificationError, "inventory differs"):
            VERIFY.verify(ROOT, changed)


if __name__ == "__main__":
    unittest.main()
