#!/usr/bin/env python3
"""Failure-path tests for the reusable Q2RTX qualification runner."""

from pathlib import Path
import os
import shlex
import subprocess
import tempfile
import unittest


RUNNER = Path(__file__).with_name("run_q2rtx_sync_ab.sh")


class Q2RtxRunner(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.source = RUNNER.read_text(encoding="utf-8")
        start = cls.source.index("live_q2_pids()\n{")
        end = cls.source.index("\n}\n\nif ! live_before", start) + 2
        cls.inspect_function = cls.source[start:end]

    def run_inspection(self, *, pgrep_output="123456789", pgrep_rc=0,
                       ps_output="Z", ps_rc=0, redirect_full=False,
                       noclobber=False, capture_open_failure=False):
        with tempfile.TemporaryDirectory() as temp:
            temp_path = Path(temp)
            pgrep = temp_path / "pgrep"
            ps = temp_path / "ps"
            pgrep.write_text(
                "#!/bin/sh\nprintf '%b' \"$MOCK_PGREP_OUTPUT\"\n"
                "exit \"$MOCK_PGREP_RC\"\n", encoding="utf-8")
            ps.write_text(
                "#!/bin/sh\nprintf '%b' \"$MOCK_PS_OUTPUT\"\n"
                "exit \"$MOCK_PS_RC\"\n", encoding="utf-8")
            pgrep.chmod(0o755)
            ps.chmod(0o755)
            if capture_open_failure:
                poisoned = temp_path / "capture-directory"
                poisoned.mkdir()
                mktemp = temp_path / "mktemp"
                mktemp.write_text(
                    f"#!/bin/sh\nprintf '%s\\n' {shlex.quote(str(poisoned))}\n",
                    encoding="utf-8")
                mktemp.chmod(0o755)
            command = f"run_dir={shlex.quote(str(temp_path))}\n"
            if noclobber:
                command += "set -o noclobber\n"
            command += self.inspect_function + "\n"
            command += "live_q2_pids"
            if redirect_full:
                command += " >/dev/full"
            command += "\n"
            environment = os.environ.copy()
            environment.update({
                "PATH": f"{temp_path}:{environment['PATH']}",
                "MOCK_PGREP_OUTPUT": pgrep_output,
                "MOCK_PGREP_RC": str(pgrep_rc),
                "MOCK_PS_OUTPUT": ps_output,
                "MOCK_PS_RC": str(ps_rc),
            })
            return subprocess.run(
                ["bash", "-c", command], text=True, capture_output=True,
                env=environment, check=False)

    def test_synchronous_harness_log(self):
        self.assertNotIn("exec > >(tee", self.source)
        self.assertIn('exec >"$run_dir/harness.log" 2>&1', self.source)

    def test_zombie_is_accepted_without_output(self):
        result = self.run_inspection(ps_output="  Z+  ")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout, "")

    def test_internal_space_is_rejected(self):
        result = self.run_inspection(ps_output="Z s")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("whitespace in ps state", result.stderr)

    def test_multiline_state_is_rejected(self):
        result = self.run_inspection(ps_output="Z\ns")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("multiline ps state", result.stderr)

    def test_trailing_blank_state_is_rejected(self):
        result = self.run_inspection(ps_output="Z\n\n")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("multiline ps state", result.stderr)

    def test_duplicate_foreground_marker_is_rejected(self):
        result = self.run_inspection(ps_output="Z++")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("malformed ps state", result.stderr)

    def test_newline_only_no_match_output_is_rejected(self):
        result = self.run_inspection(pgrep_output="\n", pgrep_rc=1)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("no-match with output", result.stderr)

    def test_noclobber_does_not_bypass_inspection(self):
        result = self.run_inspection(ps_output="S", noclobber=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout, "123456789\n")

    def test_capture_open_failure_is_rejected(self):
        result = self.run_inspection(capture_open_failure=True)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("unable to open pgrep capture", result.stderr)

    def test_nul_suffix_in_pid_is_rejected(self):
        result = self.run_inspection(pgrep_output=r"123456789\0bad")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("pgrep emitted non-text bytes", result.stderr)

    def test_nul_suffix_in_state_is_rejected(self):
        result = self.run_inspection(ps_output=r"Z\0bad")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("ps emitted non-text bytes", result.stderr)

    def test_explicit_ps_error_is_rejected_for_absent_pid(self):
        result = self.run_inspection(ps_output="inspection failed", ps_rc=2)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("ps failed", result.stderr)

    def test_ps_status_one_with_error_text_is_rejected(self):
        result = self.run_inspection(ps_output="inspection failed", ps_rc=1)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("ps failed", result.stderr)

    def test_live_pid_write_failure_is_rejected(self):
        result = self.run_inspection(ps_output="S", redirect_full=True)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("failed to record live pid", result.stderr)

    def test_warmup_uses_shell_arithmetic(self):
        self.assertNotIn("$(seq", self.source)
        self.assertIn("for ((i = 0; i < 120; ++i))", self.source)
        self.assertIn("for ((i = 0; i < 60; ++i))", self.source)

    def test_logs_and_manifest_reject_links(self):
        self.assertIn("[[ -f $console_log && ! -L $console_log ]]", self.source)
        self.assertIn("[[ -f $proton_log && ! -L $proton_log ]]", self.source)
        self.assertIn("-type f -links +1", self.source)
        self.assertIn('stat -c %h -- "$console_log"', self.source)
        self.assertIn("if ! find \"$run_dir\"", self.source)
        self.assertIn("! -L $game_dir/baseq2/logs", self.source)


if __name__ == "__main__":
    unittest.main()
