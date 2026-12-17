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
        start = cls.source.index("source_directories_unchanged()\n{")
        end = cls.source.index("\n}\n\n[[ -d $output_dir", start) + 2
        cls.source_directory_function = cls.source[start:end]
        start = cls.source.index("source_evidence_unchanged()\n{")
        end = cls.source.index("\n}\nsource_directories_unchanged", start) + 2
        cls.source_evidence_function = cls.source[start:end]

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

    def test_process_log_inode_is_pinned_before_launch(self):
        create = self.source.index('exec {process_write_fd}>"$process_log"')
        launch = self.source.index("set +e\n(")
        close = self.source.index('exec {process_write_fd}>&-')
        inspect = self.source.index('[[ -f $process_log && ! -L $process_log ]]')
        self.assertLess(create, launch)
        self.assertLess(launch, close)
        self.assertLess(close, inspect)
        self.assertIn(') >&"$process_write_fd" 2>&1', self.source)
        self.assertIn(
            '[[ $(stat -c %h -- "$process_log") == 1 ]]', self.source)
        self.assertIn(
            '[[ $(stat -Lc \'%d:%i\' -- "$process_log") == '
            '"$process_created_identity" ]]', self.source)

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
        self.assertIn('$(</proc/sys/fs/protected_hardlinks) == 1', self.source)
        self.assertIn("[[ -f $console_log && ! -L $console_log ]]", self.source)
        self.assertIn("[[ -f $proton_log && ! -L $proton_log ]]", self.source)
        self.assertIn("-type f -links +1", self.source)
        self.assertIn('stat -c %h -- "$console_log"', self.source)
        self.assertIn("if ! find \"$run_dir\"", self.source)
        self.assertIn("! -L $logs_dir", self.source)

    def test_replaced_source_directory_is_rejected(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            game = root / "game"
            logs = game / "baseq2" / "logs"
            logs.mkdir(parents=True)
            moved = game / "baseq2" / "logs.moved"
            command = f"""
set -e
game_dir={shlex.quote(str(game))}
logs_dir={shlex.quote(str(logs))}
exec {{game_fd}}<"$game_dir"
exec {{logs_fd}}<"$logs_dir"
game_identity=$(stat -Lc '%d:%i' -- "/proc/self/fd/$game_fd")
logs_identity=$(stat -Lc '%d:%i' -- "/proc/self/fd/$logs_fd")
{self.source_directory_function}
mv -- "$logs_dir" {shlex.quote(str(moved))}
ln -s -- {shlex.quote(str(moved))} "$logs_dir"
source_directories_unchanged
"""
            result = subprocess.run(
                ["bash", "-c", command], text=True, capture_output=True,
                check=False)
            self.assertNotEqual(result.returncode, 0)

    def test_final_decision_revalidates_sealed_logs(self):
        self.assertGreaterEqual(
            self.source.count('validate_q2rtx_logs.py"'), 2)
        self.assertIn('cmp -s -- "$run_dir/validation.json"', self.source)
        self.assertIn('sha256sum -c "$manifest_pending"', self.source)
        self.assertIn('-print -quit >|"$linked_inventory"', self.source)

    def test_workload_and_console_paths_are_pinned(self):
        self.assertLess(
            self.source.index('exec {console_fd}<"$console_log"'),
            self.source.index('live_q2_pids >"$run_dir/live-pids.txt"'))
        self.assertIn('install -o root -g root -m 0444', self.source)
        self.assertIn('source_evidence_unchanged', self.source)
        self.assertIn('process_log=$raw_dir/process.log', self.source)
        self.assertIn(
            'process_log_digest=$(sha256sum '
            '"/proc/self/fd/$process_log_fd"', self.source)
        self.assertIn(
            'install -o root -g root -m 0444 '
            '"/proc/self/fd/$process_log_fd"', self.source)
        self.assertIn(
            '[[ ! -e $input_dir ]]', self.source)

    def test_workload_consumes_root_controlled_input_snapshot(self):
        self.assertIn(
            'cp -a --reflink=never -- "$game_dir/." '
            '"$snapshot_game_dir/"', self.source)
        self.assertIn(
            'cp -a --reflink=never -- "$proton_root/." '
            '"$snapshot_proton_dir/"', self.source)
        self.assertIn('snapshot_inputs_unchanged', self.source)
        self.assertIn('>"$run_dir/input-pins.sha256"', self.source)
        launch = self.source[
            self.source.index("set +e\n("):
            self.source.index(") >&\"$process_write_fd\" 2>&1")]
        self.assertIn('cd "/proc/self/fd/$snapshot_game_fd"', launch)
        self.assertIn('LD_PRELOAD="$shim_exec_path"', launch)
        self.assertIn('"$snapshot_proton"', launch)
        self.assertNotIn('/proc/self/fd/$proton_fd', launch)
        self.assertNotIn('/proc/self/fd/$shim_fd', launch)
        self.assertIn('mkdir -m 0700 "$input_dir"', self.source)
        self.assertIn('chmod 0555 "$input_dir"', self.source)
        self.assertIn('input symlink reaches workload logs', self.source)
        self.assertIn(
            "if ! snapshot_inputs_unchanged; then", launch)

    def test_logs_are_frozen_before_snapshot(self):
        self.assertIn(
            'install -o "$player" -g "$player" -m 0600 /dev/null '
            '"$console_log"', self.source)
        self.assertIn(
            'chmod 0444 "$console_log" "$proton_log" "$process_log"',
            self.source)
        self.assertIn(
            'chown root:root "$console_log" "$proton_log" "$process_log"',
            self.source)
        self.assertIn('HOLD workload log writer survived', self.source)
        self.assertIn(
            '[[ $(stat -Lc %h -- "/proc/self/fd/$process_log_fd") == 0 ]]',
            self.source)

    def test_manifest_is_relative_and_seals_decision(self):
        self.assertIn("printf 'RUN_PASS=%s\\n' \"$run_id\" >\"$decision_pending\"",
                      self.source)
        self.assertIn("-printf '%P\\0'", self.source)
        self.assertIn('(cd "$run_dir" && sha256sum -c "$manifest_pending")',
                      self.source)
        self.assertIn(
            'install -o root -g root -m 0444 "$decision_pending" '
            '"$run_dir/decision.txt"', self.source)

    def test_descriptor_limit_lowers_soft_before_hard(self):
        self.assertLess(self.source.index('ulimit -Sn "$nofile"'),
                        self.source.index('ulimit -Hn "$nofile"'))

    def test_same_size_source_rewrite_is_rejected(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            console = root / "console.log"
            proton = root / "proton.log"
            process = root / "process.log"
            for path in (console, proton, process):
                path.write_text("clean-data", encoding="ascii")
            command = f"""
set -e
console_log={shlex.quote(str(console))}
proton_log={shlex.quote(str(proton))}
process_log={shlex.quote(str(process))}
exec {{console_fd}}<"$console_log"
exec {{proton_log_fd}}<"$proton_log"
exec {{process_log_fd}}<"$process_log"
console_identity=$(stat -Lc '%d:%i:%s:%h' -- "/proc/self/fd/$console_fd")
proton_log_identity=$(stat -Lc '%d:%i:%s:%h' -- "/proc/self/fd/$proton_log_fd")
process_log_identity=$(stat -Lc '%d:%i:%s:%h' -- "/proc/self/fd/$process_log_fd")
console_digest=$(sha256sum "/proc/self/fd/$console_fd" | awk '{{print $1}}')
proton_log_digest=$(sha256sum "/proc/self/fd/$proton_log_fd" | awk '{{print $1}}')
process_log_digest=$(sha256sum "/proc/self/fd/$process_log_fd" | awk '{{print $1}}')
{self.source_evidence_function}
source_evidence_unchanged
printf fatalerror >"$console_log"
source_evidence_unchanged
"""
            result = subprocess.run(
                ["bash", "-c", command], text=True, capture_output=True,
                check=False)
            self.assertNotEqual(result.returncode, 0)

    def test_new_source_hardlink_is_rejected(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            console = root / "console.log"
            proton = root / "proton.log"
            process = root / "process.log"
            for path in (console, proton, process):
                path.write_text("clean-data", encoding="ascii")
            command = f"""
set -e
console_log={shlex.quote(str(console))}
proton_log={shlex.quote(str(proton))}
process_log={shlex.quote(str(process))}
exec {{console_fd}}<"$console_log"
exec {{proton_log_fd}}<"$proton_log"
exec {{process_log_fd}}<"$process_log"
console_identity=$(stat -Lc '%d:%i:%s:%h' -- "/proc/self/fd/$console_fd")
proton_log_identity=$(stat -Lc '%d:%i:%s:%h' -- "/proc/self/fd/$proton_log_fd")
process_log_identity=$(stat -Lc '%d:%i:%s:%h' -- "/proc/self/fd/$process_log_fd")
console_digest=$(sha256sum "/proc/self/fd/$console_fd" | awk '{{print $1}}')
proton_log_digest=$(sha256sum "/proc/self/fd/$proton_log_fd" | awk '{{print $1}}')
process_log_digest=$(sha256sum "/proc/self/fd/$process_log_fd" | awk '{{print $1}}')
{self.source_evidence_function}
source_evidence_unchanged
ln "$process_log" {shlex.quote(str(root / 'retained-process.log'))}
source_evidence_unchanged
"""
            result = subprocess.run(
                ["bash", "-c", command], text=True, capture_output=True,
                check=False)
            self.assertNotEqual(result.returncode, 0)

    def test_unlinked_writer_cannot_change_sealed_snapshot(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            source = root / "source.log"
            sealed = root / "sealed.log"
            source.write_text("clean-data", encoding="ascii")
            command = f"""
set -e
exec {{writer_fd}}<>{shlex.quote(str(source))}
install -m 0444 /proc/self/fd/$writer_fd {shlex.quote(str(sealed))}
rm -- {shlex.quote(str(source))}
printf fatalerror >&$writer_fd
[[ $(cat {shlex.quote(str(sealed))}) == clean-data ]]
"""
            result = subprocess.run(
                ["bash", "-c", command], text=True, capture_output=True,
                check=False)
            self.assertEqual(result.returncode, 0, result.stderr)


if __name__ == "__main__":
    unittest.main()
