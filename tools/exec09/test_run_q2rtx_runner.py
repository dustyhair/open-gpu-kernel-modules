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
        start = cls.source.index("sha256_file()\n{")
        end = cls.source.index("\n}\n\nsha256_descriptor", start) + 2
        cls.sha256_function = cls.source[start:end]
        start = cls.source.index("sha256_descriptor()\n{")
        end = cls.source.index("\n}\n\n[[ -d $output_dir", start) + 2
        cls.sha256_descriptor_function = cls.source[start:end]
        start = cls.source.index("cleanup_temporary()\n{")
        end = cls.source.index("\n}\ntrap cleanup_temporary EXIT", start) + 2
        cls.cleanup_function = cls.source[start:end]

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
        create = self.source.index(
            'exec {process_write_fd}>"/proc/self/fd/$process_guard_fd"')
        launch = self.source.index("set +e\n(")
        close = self.source.index('exec {process_write_fd}>&-')
        inspect = self.source.index('[[ -f $process_log && ! -L $process_log ]]')
        self.assertLess(create, launch)
        self.assertLess(launch, close)
        self.assertLess(close, inspect)
        self.assertIn(') >&"$process_write_fd" 2>&1', self.source)
        self.assertIn(
            'mkfifo -m 0600 "$console_endpoint" "$proton_endpoint" '
            '"$process_endpoint"', self.source)
        self.assertIn(
            'exec cat <&"$process_read_fd" >&"$process_capture_fd"',
            self.source)
        self.assertIn('process_endpoint_identity=$(stat -Lc', self.source)
        self.assertIn('endpoints_unchanged', self.source)
        self.assertIn(
            'process_created_identity=$(stat -Lc \'%d:%i\' -- '
            '"/proc/self/fd/$process_log_fd")', self.source)
        self.assertIn(
            '[[ $(stat -c %h -- "$process_log") == 1 ]]', self.source)
        self.assertLess(close, self.source.index('if ! wait "$collector"', close))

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
        self.assertIn(
            '[[ $revalidation_digest == "$validation_digest" ]]',
            self.source)
        self.assertGreaterEqual(
            self.source.count('regular_file.py" verify'), 4)
        self.assertEqual(self.source.count('--exact --allow-extra'), 4)
        self.assertIn(
            '--expected "q2rtx-console.log=$console_digest"', self.source)
        self.assertIn('-print -quit >|"$linked_inventory"', self.source)

    def run_cleanup(self, *, published, fail_temporary=False,
                    fail_input_cleanup=False, partial_shim=False,
                    completed=False, exit_code=74):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        root = Path(temporary.name)
        run_dir = root / "run"
        run_dir.mkdir()
        (run_dir / "decision.txt").write_text("RUN_PASS=01-A\n")
        (run_dir / "SHA256SUMS").write_text("manifest\n")
        pending = root / "pending"
        pending.write_text("pending\n")
        shim = root / "shim"
        input_dir = root / "task-input"
        if fail_input_cleanup:
            input_dir.mkdir()
            (input_dir / "retained").write_text("retain\n", encoding="utf-8")
        if partial_shim:
            shim.write_text("partial\n")
        environment = os.environ.copy()
        if fail_temporary or fail_input_cleanup:
            fake_bin = root / "bin"
            fake_bin.mkdir()
            fake_rm = fake_bin / "rm"
            fake_rm.write_text(
                "#!/bin/sh\n"
                f"case \" $* \" in *' {pending} '*) exit 71;; esac\n"
                "exec /bin/rm \"$@\"\n", encoding="utf-8")
            fake_rm.chmod(0o755)
            fake_find = fake_bin / "find"
            fake_find.write_text(
                "#!/bin/sh\n"
                f"case \"$1\" in {input_dir}) exit 71;; esac\n"
                "exec /usr/bin/find \"$@\"\n", encoding="utf-8")
            fake_find.chmod(0o755)
            environment["PATH"] = f"{fake_bin}:{environment['PATH']}"
        command = f"""
set -euo pipefail
run_dir={shlex.quote(str(run_dir))}
input_dir={shlex.quote(str(input_dir if fail_input_cleanup else root / 'absent-input'))}
manifest_pending={shlex.quote(str(pending)) if fail_temporary else ''}
decision_pending=
linked_inventory=
shim_exec_path={shlex.quote(str(shim))}
shim_exec_created={1 if partial_shim else 0}
completed={1 if completed else 0}
{self.cleanup_function}
trap cleanup_temporary EXIT
exit {exit_code}
"""
        result = subprocess.run(
            ["bash", "-c", command], text=True, capture_output=True,
            env=environment, check=False)
        return result, run_dir, pending, shim

    def test_final_failure_revokes_publication(self):
        result, run_dir, _, _ = self.run_cleanup(published=True)
        self.assertEqual(result.returncode, 74, result.stderr)
        self.assertFalse((run_dir / "decision.txt").exists())
        self.assertFalse((run_dir / "SHA256SUMS").exists())

    def test_manifest_failure_leaves_no_publication(self):
        result, run_dir, _, _ = self.run_cleanup(published=False)
        self.assertEqual(result.returncode, 74, result.stderr)
        self.assertFalse((run_dir / "decision.txt").exists())
        self.assertFalse((run_dir / "SHA256SUMS").exists())

    def test_cleanup_failure_still_revokes_publication(self):
        result, run_dir, pending, _ = self.run_cleanup(
            published=True, fail_temporary=True, exit_code=0)
        self.assertEqual(result.returncode, 71, result.stderr)
        self.assertTrue(pending.exists())
        self.assertFalse((run_dir / "decision.txt").exists())
        self.assertFalse((run_dir / "SHA256SUMS").exists())

    def test_partial_shim_is_removed_on_failure(self):
        result, _, _, shim = self.run_cleanup(
            published=False, partial_shim=True)
        self.assertEqual(result.returncode, 74, result.stderr)
        self.assertFalse(shim.exists())

    def test_late_cleanup_failure_revokes_completed_publication(self):
        result, run_dir, _, _ = self.run_cleanup(
            published=True, fail_input_cleanup=True, completed=True,
            exit_code=0)
        self.assertEqual(result.returncode, 71, result.stderr)
        self.assertFalse((run_dir / "decision.txt").exists())
        self.assertFalse((run_dir / "SHA256SUMS").exists())

    def test_process_fifo_replacement_cannot_divert_pinned_stream(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            endpoint = root / "process.pipe"
            replacement = root / "replacement"
            capture = root / "capture"
            command = f"""
set -euo pipefail
mkfifo {shlex.quote(str(endpoint))}
exec {{guard}}<>{shlex.quote(str(endpoint))}
exec {{reader}}<{shlex.quote(str(endpoint))}
( exec {{guard}}>&-; exec cat <&$reader >{shlex.quote(str(capture))} ) &
collector=$!
exec {{writer}}>/proc/self/fd/$guard
rm -- {shlex.quote(str(endpoint))}
printf clean >{shlex.quote(str(endpoint))}
printf 'fatal error\n' >&$writer
exec {{writer}}>&- {{guard}}>&- {{reader}}<&-
wait "$collector"
[[ $(cat {shlex.quote(str(capture))}) == 'fatal error' ]]
[[ $(cat {shlex.quote(str(endpoint))}) == clean ]]
"""
            result = subprocess.run(
                ["bash", "-c", command], text=True, capture_output=True,
                timeout=2, check=False)
            self.assertEqual(result.returncode, 0, result.stderr)

    def test_process_fifo_writer_cannot_read_back_diagnostics(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            endpoint = root / "process.pipe"
            capture = root / "capture"
            command = f"""
set -euo pipefail
mkfifo {shlex.quote(str(endpoint))}
exec {{guard}}<>{shlex.quote(str(endpoint))}
exec {{reader}}<{shlex.quote(str(endpoint))}
( exec {{guard}}>&-; exec cat <&$reader >{shlex.quote(str(capture))} ) &
collector=$!
exec {{writer}}>/proc/self/fd/$guard
flags=$(awk '$1 == "flags:" {{ print $2 }}' /proc/self/fdinfo/$writer)
(( (8#$flags & 3) == 1 ))
WRITER_FD=$writer python3 - <<'PY'
import errno
import os
fd = int(os.environ["WRITER_FD"])
os.write(fd, b"VK_ERROR_DEVICE_LOST\\n")
try:
    os.read(fd, 1)
except OSError as error:
    assert error.errno == errno.EBADF
else:
    raise SystemExit("write-only FIFO was readable")
PY
exec {{writer}}>&- {{guard}}>&- {{reader}}<&-
wait "$collector"
[[ $(cat {shlex.quote(str(capture))}) == VK_ERROR_DEVICE_LOST ]]
"""
            result = subprocess.run(
                ["bash", "-c", command], text=True, capture_output=True,
                timeout=2, check=False)
            self.assertEqual(result.returncode, 0, result.stderr)

    def test_workload_and_console_paths_are_pinned(self):
        self.assertLess(
            self.source.index('exec {console_fd}<"$console_log"'),
            self.source.index('live_q2_pids >"$run_dir/live-pids.txt"'))
        self.assertIn('install -o root -g root -m 0444', self.source)
        self.assertIn('source_evidence_unchanged', self.source)
        self.assertIn('process_log=$raw_dir/process.capture', self.source)
        self.assertIn(
            'initial_process_log_digest=$(sha256_descriptor '
            '"/proc/self/fd/$process_log_fd")', self.source)
        self.assertIn(
            '[[ $(sha256_file "$run_dir/process.log") == '
            '"$process_log_digest" ]]', self.source)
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
        self.assertIn('validate_snapshot_tree.py', self.source)
        self.assertIn('validate_snapshot_tree.py" --check-only', launch)
        self.assertIn(
            "if ! snapshot_inputs_unchanged; then", launch)

    def test_logs_are_frozen_before_snapshot(self):
        self.assertIn(
            'install -o root -g root -m 0600 /dev/null "$capture"',
            self.source)
        self.assertIn(
            'mkfifo -m 0600 "$console_endpoint" "$proton_endpoint" '
            '"$process_endpoint"', self.source)
        self.assertIn(
            'chown root:root "$console_endpoint" "$proton_endpoint" '
            '"$process_endpoint"', self.source)
        self.assertIn(
            'chmod 0622 "$console_endpoint" "$proton_endpoint"',
            self.source)
        self.assertNotIn(
            'chown "$player:$player" "$console_endpoint"', self.source)
        self.assertIn(
            'chmod 0444 "$console_log" "$proton_log" "$process_log"',
            self.source)
        self.assertIn('check_log_writers.py', self.source)
        self.assertIn(
            '[[ $(stat -Lc %h -- "/proc/self/fd/$process_log_fd") == 0 ]]',
            self.source)

    def test_manifest_is_relative_and_seals_decision(self):
        self.assertIn("printf 'RUN_PASS=%s\\n' \"$run_id\" | \\",
                      self.source)
        self.assertIn(
            'regular_file.py" write "$decision_pending"', self.source)
        self.assertIn('regular_file.py" build "$run_dir"', self.source)
        self.assertIn('--synthetic "decision.txt=$decision_digest"', self.source)
        manifest_move = self.source.index(
            'mv -- "$manifest_pending" "$run_dir/SHA256SUMS"')
        decision_move = self.source.index(
            'mv -- "$decision_pending" "$run_dir/decision.txt"')
        published = self.source.index("completed=1", decision_move)
        self.assertLess(manifest_move, decision_move)
        self.assertLess(decision_move, published)
        self.assertIn('cleanup_rc != 0 || ! completion', self.source)
        self.assertIn("trap 'exit 143' TERM", self.source)
        # Signals are ignored only inside EXIT cleanup, never across the final
        # publication window.
        self.assertEqual(self.source.count("trap '' HUP INT TERM"), 1)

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
{self.sha256_function}
{self.sha256_descriptor_function}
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
{self.sha256_function}
{self.sha256_descriptor_function}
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

    def test_inherited_process_writer_cannot_seek_or_erase_fault(self):
        with tempfile.TemporaryDirectory() as temp:
            capture = Path(temp) / "process.log"
            reader, writer = os.pipe()
            with capture.open("wb") as output:
                collector = subprocess.Popen(
                    ["cat"], stdin=reader, stdout=output, close_fds=True)
                os.close(reader)
                program = (
                    "import errno,os\n"
                    "os.write(2,b'fatal error\\n')\n"
                    "try:\n"
                    " os.lseek(2,0,os.SEEK_SET)\n"
                    " raise SystemExit(90)\n"
                    "except OSError as e:\n"
                    " assert e.errno == errno.ESPIPE\n"
                    "os.write(2,b'clean line\\n')\n")
                child = subprocess.run(
                    ["python3", "-c", program], stderr=writer,
                    close_fds=True, check=False)
                os.close(writer)
                self.assertEqual(child.returncode, 0)
                self.assertEqual(collector.wait(timeout=2), 0)
            self.assertEqual(
                capture.read_bytes(), b"fatal error\nclean line\n")

    def test_checksum_output_with_failed_status_is_rejected(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            payload = root / "payload"
            payload.write_bytes(b"payload")
            fake = root / "regular_file.py"
            fake.write_text(
                "#!/bin/sh\nprintf '%064d\\n' 0\n"
                "exit 73\n", encoding="utf-8")
            fake.chmod(0o755)
            command = (f"script_dir={shlex.quote(str(root))}\n" +
                       self.sha256_function + "\nsha256_file \"$1\"\n")
            result = subprocess.run(
                ["bash", "-c", command, "bash", str(payload)],
                text=True, capture_output=True, check=False)
            self.assertNotEqual(result.returncode, 0)

    def test_partial_shim_install_is_cleanup_armed(self):
        armed = self.source.index("shim_exec_created=1")
        install = self.source.index(
            'install -o root -g root -m 0555 "$snapshot_shim" '
            '"$shim_exec_path"')
        removed = self.source.index('rm -- "$shim_exec_path"', install)
        decision = self.source.index("decision_pending=$run_dir", removed)
        self.assertLess(armed, install)
        self.assertLess(install, removed)
        self.assertLess(removed, decision)


if __name__ == "__main__":
    unittest.main()
