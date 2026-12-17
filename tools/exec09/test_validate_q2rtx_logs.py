#!/usr/bin/env python3
"""Adversarial tests for fresh Q2RTX observation validation."""

import importlib.util
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


MODULE_PATH = Path(__file__).with_name("validate_q2rtx_logs.py")
SPEC = importlib.util.spec_from_file_location("validate_q2rtx_logs", MODULE_PATH)
VALIDATE = importlib.util.module_from_spec(SPEC)
assert SPEC.loader is not None
SPEC.loader.exec_module(VALIDATE)

CONSOLE = r"""
Engine version: q2rtx 1.8.1-master-2ab526ae, built on Dec 10 2025
Using VK_KHR_ray_query
FP16 support: yes
Loaded game library from .\baseq2\gamex86_64.dll
SpawnServer: demo1
Outer Base
loading demo1
0.728000 seconds (175.824158 fps)
0.729000 seconds (175.582977 fps)
==== ShutdownGame ====
"""
PROTON = (
    VALIDATE.PROTON_VERSION + "\n"
    "SteamGameId: 1089130\n"
    f"Command: {VALIDATE.EXPECTED_COMMAND!r}\n"
    "wineserver: using server-side synchronization.\n")


class Q2RtxLogValidator(unittest.TestCase):
    def test_exact_observation(self):
        result = VALIDATE.validate(CONSOLE, PROTON, "", "esync")
        self.assertEqual(result["observed_sync"], "server")
        self.assertEqual(len(result["timerefresh"]), 2)
        self.assertEqual(result["timerefresh"][0]["fps"], "175.824158")

    def test_workload_identity_changes_are_rejected(self):
        cases = (
            (CONSOLE.replace("q2rtx 1.8.1", "q2rtx 1.8.2"), PROTON),
            (CONSOLE.replace("demo1", "demo2"), PROTON),
            (CONSOLE, PROTON.replace("1280x720", "1920x1080")),
            (CONSOLE, PROTON.replace("experimental-11.0", "experimental-12.0")),
        )
        for console, proton in cases:
            with self.subTest(console=console[:60], proton=proton[:60]), \
                    self.assertRaises(VALIDATE.ValidationError):
                VALIDATE.validate(console, proton, "", "esync")

    def test_conflicting_workload_identity_is_rejected(self):
        cases = (
            (CONSOLE.replace(
                "Using VK_KHR_ray_query",
                "Engine version: other\nUsing VK_KHR_ray_query"), PROTON),
            (CONSOLE.replace(
                "Outer Base", "SpawnServer: demo2\nOuter Base"), PROTON),
            (CONSOLE.replace(
                "0.728000 seconds", "loading demo2\n0.728000 seconds"), PROTON),
            (CONSOLE, PROTON + "Proton: conflicting\n"),
            (CONSOLE, PROTON + "SteamGameId: 999\n"),
            (CONSOLE, PROTON + "Command: ['./q2rtx.exe', '+set', "
             "'vid_geometry', '1920x1080', '+map', 'demo2']\n"),
        )
        for console, proton in cases:
            with self.subTest(console=console[-100:], proton=proton[-100:]), \
                    self.assertRaises(VALIDATE.ValidationError):
                VALIDATE.validate(console, proton, "", "esync")

    def test_whitespace_obfuscated_identity_is_rejected(self):
        cases = (
            ("console", "\tEngine version:\tconflicting"),
            ("console", "  SpawnServer:\tdemo2"),
            ("console", "\tloading\tdemo2"),
            ("proton", "\tProton:\tconflicting"),
            ("proton", "  SteamGameId:\t999"),
            ("proton", "\tCommand:\t['./other.exe']"),
        )
        for source, record in cases:
            console, proton = CONSOLE, PROTON
            if source == "console":
                console += record + "\n"
            else:
                proton += record + "\n"
            with self.subTest(source=source, record=record), \
                    self.assertRaises(VALIDATE.ValidationError):
                VALIDATE.validate(console, proton, "", "server")

    def test_identity_records_in_wrong_log_are_rejected(self):
        cases = (
            ("process", "\tProton\t: conflicting"),
            ("process", "  SteamGameId \t: 999"),
            ("process", "\tCommand : ['./other.exe']"),
            ("proton", "\tEngine\tversion : other"),
            ("proton", "  SpawnServer \t: demo2"),
            ("process", "[2026-12-16 22:48:31] \tloading\tdemo2"),
        )
        for source, record in cases:
            logs = {"console": CONSOLE, "proton": PROTON, "process": ""}
            logs[source] += record + "\n"
            with self.subTest(source=source, record=record), \
                    self.assertRaises(VALIDATE.ValidationError):
                VALIDATE.validate(logs["console"], logs["proton"],
                                  logs["process"], "server")

    def test_loading_must_precede_measurements(self):
        changed = CONSOLE.replace("loading demo1\n", "")
        changed = changed.replace(
            "==== ShutdownGame ====", "loading demo1\n==== ShutdownGame ====")
        with self.assertRaisesRegex(
                VALIDATE.ValidationError, "out of order"):
            VALIDATE.validate(changed, PROTON, "", "server")

    def test_geometry_claim_is_explicitly_request_only(self):
        result = VALIDATE.validate(CONSOLE, PROTON, "", "server")
        self.assertEqual(result["requested_geometry"], "1280x720+100+100")
        self.assertEqual(result["observed_geometry"],
                         "NOT_EMITTED_BY_WORKLOAD")

    def test_split_identity_records_are_rejected(self):
        mutations = (
            ("proton", "SteamGameId\n : 999"),
            ("proton", "Command\n: ['other.exe']"),
            ("console", "Engine\nversion: other"),
            ("console", "loading\ndemo2"),
            ("console", "loading\nbase1"),
            ("console", "load\ning base1"),
            ("console", "Spawn\nServer: base1"),
        )
        for source, record in mutations:
            with self.subTest(source=source, record=record), \
                    self.assertRaisesRegex(
                        VALIDATE.ValidationError, "ambiguous split"):
                VALIDATE.validate(
                    CONSOLE + ("\n" + record if source == "console" else ""),
                    PROTON + ("\n" + record if source == "proton" else ""),
                    "", "server")

    def test_split_negative_required_measurement_is_rejected(self):
        changed = CONSOLE.replace(
            "0.728000 seconds", "-\n0.728000 seconds", 1)
        with self.assertRaisesRegex(
                VALIDATE.ValidationError, "finite and positive"):
            VALIDATE.validate(changed, PROTON, "", "server")

    def test_adjacent_split_map_record_is_rejected(self):
        for conflict in (
                "load\ning demo2",
                'load\ning "demo2"',
                "load\ning /maps/demo2.bsp",
                "load\ning *demo2"):
            changed = CONSOLE.replace(
                "loading demo1", f"loading demo1\n{conflict}")
            with self.subTest(conflict=conflict), self.assertRaisesRegex(
                    VALIDATE.ValidationError, "ambiguous split"):
                VALIDATE.validate(changed, PROTON, "", "server")

    def test_conflicting_fp16_and_library_records_are_rejected(self):
        for record in (
                "FP16 support: no",
                r"Loaded game library from .\baseq2\other.dll"):
            with self.subTest(record=record), self.assertRaisesRegex(
                    VALIDATE.ValidationError, "ambiguous split"):
                VALIDATE.validate(CONSOLE + "\n" + record, PROTON, "",
                                  "server")

    def test_special_standalone_log_is_rejected_without_blocking(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            console = root / "console"
            proton = root / "proton"
            console.write_text(CONSOLE, encoding="utf-8")
            proton.write_text(PROTON, encoding="utf-8")
            fifo = root / "process"
            os.mkfifo(fifo)
            for process in (fifo, Path("/dev/null")):
                result = subprocess.run(
                    [sys.executable, str(MODULE_PATH),
                     "--console", str(console), "--proton", str(proton),
                     "--process", str(process), "--requested-sync", "server"],
                    text=True, capture_output=True, timeout=2, check=False)
                with self.subTest(process=process):
                    self.assertNotEqual(result.returncode, 0)
                    self.assertIn("not a regular file", result.stderr)

    def test_hardlinked_standalone_logs_are_rejected(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            paths = {
                "console": root / "console",
                "proton": root / "proton",
                "process": root / "process",
            }
            paths["console"].write_text(CONSOLE, encoding="utf-8")
            paths["proton"].write_text(PROTON, encoding="utf-8")
            paths["process"].write_text("", encoding="utf-8")
            for name, path in paths.items():
                link = root / f"{name}.link"
                link.hardlink_to(path)
                result = subprocess.run(
                    [sys.executable, str(MODULE_PATH),
                     "--console", str(paths["console"]),
                     "--proton", str(paths["proton"]),
                     "--process", str(paths["process"]),
                     "--requested-sync", "server"],
                    text=True, capture_output=True, timeout=2, check=False)
                with self.subTest(name=name):
                    self.assertNotEqual(result.returncode, 0)
                    self.assertIn("multiply linked", result.stderr)
                link.unlink()

    def test_additional_ntsync_signal_is_rejected(self):
        with self.assertRaisesRegex(
                VALIDATE.ValidationError, "ambiguous synchronization"):
            VALIDATE.validate(
                CONSOLE, PROTON + "ntsync: up and running.\n", "", "esync")

    def test_trailing_space_ntsync_signal_is_rejected(self):
        with self.assertRaisesRegex(
                VALIDATE.ValidationError, "ambiguous synchronization"):
            VALIDATE.validate(
                CONSOLE, PROTON + "ntsync: up and running.   \n", "", "esync")

    def test_fsync_signal_is_rejected(self):
        with self.assertRaisesRegex(
                VALIDATE.ValidationError, "ambiguous synchronization"):
            VALIDATE.validate(
                CONSOLE, PROTON + "fsync: up and running.\n", "", "esync")

    def test_whitespace_obfuscated_sync_signals_are_rejected(self):
        for signal in (
                "fsync: up  and running.",
                "esync : up and running.",
                "ntsync:\tup\tand\trunning."):
            with self.subTest(signal=signal), self.assertRaisesRegex(
                    VALIDATE.ValidationError, "ambiguous synchronization"):
                VALIDATE.validate(CONSOLE, PROTON + signal + "\n", "", "esync")

    def test_process_ntsync_signal_is_rejected(self):
        with self.assertRaisesRegex(
                VALIDATE.ValidationError, "ambiguous synchronization"):
            VALIDATE.validate(
                CONSOLE, PROTON, "ntsync: up and running.\n", "esync")

    def test_cross_line_ntsync_signal_is_rejected(self):
        with self.assertRaisesRegex(
                VALIDATE.ValidationError, "ambiguous synchronization"):
            VALIDATE.validate(
                CONSOLE, PROTON, "ntsync:\n up and running.\n", "esync")

    def test_timestamp_wrapped_signals_and_faults_are_rejected(self):
        timestamp = "[2026-12-16 22:48] "
        cases = (
            ("proton", "ntsync:\n" + timestamp + "up and running."),
            ("proton", "WARNING:\n" + timestamp +
             "Low file descriptor limit"),
            ("process", "fatal\n" + timestamp + "error"),
            ("console", "device\n" + timestamp + "lost"),
        )
        for source, message in cases:
            logs = {"console": CONSOLE, "proton": PROTON, "process": ""}
            logs[source] += message + "\n"
            with self.subTest(source=source, message=message), \
                    self.assertRaises(VALIDATE.ValidationError):
                VALIDATE.validate(logs["console"], logs["proton"],
                                  logs["process"], "esync")

    def test_second_resolution_timestamp_wrapping_is_rejected(self):
        timestamp = "[2026-12-16 22:48:31] "
        cases = (
            ("proton", "ntsync:\n" + timestamp + "up and running."),
            ("proton", "WARNING:\n" + timestamp +
             "Low file descriptor limit"),
            ("process", "fatal\n" + timestamp + "error"),
            ("console", "VK_ERROR_DEVICE_\n" + timestamp + "LOST"),
        )
        for source, message in cases:
            logs = {"console": CONSOLE, "proton": PROTON, "process": ""}
            logs[source] += message + "\n"
            with self.subTest(source=source, message=message), \
                    self.assertRaises(VALIDATE.ValidationError):
                VALIDATE.validate(logs["console"], logs["proton"],
                                  logs["process"], "esync")

    def test_timestamp_wrapping_inside_keywords_is_rejected(self):
        timestamp = "[2026-12-16 22:48:31] "
        cases = (
            ("console", "VK_ERROR_\n" + timestamp + "DEVICE_LOST"),
            ("proton", "ntsync: up and run\n" + timestamp + "ning."),
            ("proton", "WARNING: Low file descrip\n" + timestamp +
             "tor limit"),
        )
        for source, message in cases:
            logs = {"console": CONSOLE, "proton": PROTON, "process": ""}
            logs[source] += message + "\n"
            with self.subTest(source=source, message=message), \
                    self.assertRaises(VALIDATE.ValidationError):
                VALIDATE.validate(logs["console"], logs["proton"],
                                  logs["process"], "esync")

    def test_split_shutdown_keyword_is_rejected(self):
        changed = CONSOLE.replace(
            "Outer Base\n",
            "Outer Base\n==== Shut\n"
            "[2026-12-16 22:48:31] downGame ====\n")
        with self.assertRaisesRegex(
                VALIDATE.ValidationError, "semantic console marker"):
            VALIDATE.validate(changed, PROTON, "", "server")

    def test_split_extra_measurement_is_rejected(self):
        changed = CONSOLE.replace(
            "==== ShutdownGame ====",
            "-0.500 sec\n[2026-12-16 22:48:31] onds "
            "(-1.000 f\n[2026-12-16 22:48:31] ps)\n"
            "==== ShutdownGame ====")
        with self.assertRaisesRegex(
                VALIDATE.ValidationError, "semantic timerefresh"):
            VALIDATE.validate(changed, PROTON, "", "server")

    def test_split_nonfinite_and_truncated_measurements_are_rejected(self):
        timestamp = "[2026-12-16 22:48:31] "
        records = (
            "inf sec\n" + timestamp + "onds (nan f\n" + timestamp + "ps)",
            "0.500 sec\n" + timestamp + "onds (",
            "-\n" + timestamp + "0.500 sec\n" + timestamp +
            "onds (100 f\n" + timestamp + "ps)",
        )
        for record in records:
            changed = CONSOLE.replace(
                "==== ShutdownGame ====", record + "\n==== ShutdownGame ====")
            with self.subTest(record=record), self.assertRaisesRegex(
                    VALIDATE.ValidationError, "semantic timerefresh"):
                VALIDATE.validate(changed, PROTON, "", "server")

    def test_nul_evidence_is_rejected(self):
        for source in ("console", "proton", "process"):
            logs = {"console": CONSOLE, "proton": PROTON, "process": ""}
            logs[source] += "\0hidden\n"
            with self.subTest(source=source), self.assertRaisesRegex(
                    VALIDATE.ValidationError, "NUL byte"):
                VALIDATE.validate(logs["console"], logs["proton"],
                                  logs["process"], "server")

    def test_cross_line_required_server_signal_is_rejected(self):
        with self.assertRaisesRegex(
                VALIDATE.ValidationError, "exact server synchronization"):
            VALIDATE.validate(
                CONSOLE,
                PROTON.replace(
                    "wineserver: using server-side synchronization.\n",
                    "wineserver: using server-side\n synchronization.\n"),
                "", "server")

    def test_obfuscated_low_fd_warning_is_rejected(self):
        warnings = (
            "WARNING: Low  file descriptor limit",
            "WARNING : Low file descriptor limit",
            "WARNING:Low file descriptor limit",
        )
        for source in ("console", "proton", "process"):
            for warning in warnings:
                logs = {"console": CONSOLE, "proton": PROTON, "process": ""}
                logs[source] += warning + "\n"
                with self.subTest(source=source, warning=warning), \
                        self.assertRaisesRegex(
                            VALIDATE.ValidationError, "low-FD warning"):
                    VALIDATE.validate(logs["console"], logs["proton"],
                                      logs["process"], "esync")

    def test_proton_device_loss_is_rejected(self):
        with self.assertRaisesRegex(VALIDATE.ValidationError, "proton log"):
            VALIDATE.validate(CONSOLE, PROTON + "VK_ERROR_DEVICE_LOST\n",
                              "", "server")

    def test_process_fatal_error_is_rejected(self):
        with self.assertRaisesRegex(VALIDATE.ValidationError, "process log"):
            VALIDATE.validate(CONSOLE, PROTON, "fatal error", "server")

    def test_preload_failure_is_rejected(self):
        failure = (
            "ERROR: ld.so: object '/path with spaces/memfd-shim.so' from "
            "LD_PRELOAD cannot be preloaded (cannot open shared object file): "
            "ignored.\n")
        with self.assertRaisesRegex(VALIDATE.ValidationError, "process log"):
            VALIDATE.validate(CONSOLE, PROTON, failure, "server")

    def test_whitespace_obfuscated_faults_are_rejected(self):
        for fault in ("fatal  error", "device\tlost"):
            with self.subTest(fault=fault), self.assertRaisesRegex(
                    VALIDATE.ValidationError, "process log"):
                VALIDATE.validate(CONSOLE, PROTON, fault, "server")

    def test_zero_fps_is_rejected(self):
        changed = CONSOLE.replace("175.824158 fps", "0.000000 fps")
        with self.assertRaisesRegex(VALIDATE.ValidationError, "positive"):
            VALIDATE.validate(changed, PROTON, "", "server")

    def test_overflowing_fps_is_rejected(self):
        huge = "9" * 400
        changed = CONSOLE.replace("175.824158 fps", f"{huge} fps")
        with self.assertRaisesRegex(VALIDATE.ValidationError, "finite"):
            VALIDATE.validate(changed, PROTON, "", "server")

    def test_negative_elapsed_record_is_rejected(self):
        changed = CONSOLE.replace("0.728000 seconds", "-0.728000 seconds")
        with self.assertRaisesRegex(
                VALIDATE.ValidationError, "malformed|positive"):
            VALIDATE.validate(changed, PROTON, "", "server")

    def test_extra_negative_fps_record_is_rejected(self):
        changed = CONSOLE.replace(
            "==== ShutdownGame ====",
            "0.500000 seconds (-1.000000 fps)\n==== ShutdownGame ====")
        with self.assertRaisesRegex(
                VALIDATE.ValidationError, "exactly two"):
            VALIDATE.validate(changed, PROTON, "", "server")

    def test_extra_measurement_is_rejected(self):
        changed = CONSOLE.replace(
            "==== ShutdownGame ====",
            "0.700000 seconds (180.000000 fps)\n==== ShutdownGame ====")
        with self.assertRaisesRegex(
                VALIDATE.ValidationError, "exactly two"):
            VALIDATE.validate(changed, PROTON, "", "server")

    def test_truncated_measurement_is_rejected(self):
        changed = CONSOLE.replace(
            "==== ShutdownGame ====",
            "0.900000 seconds (\n==== ShutdownGame ====")
        with self.assertRaisesRegex(
                VALIDATE.ValidationError, "exactly two"):
            VALIDATE.validate(changed, PROTON, "", "server")

    def test_compact_malformed_measurement_is_rejected(self):
        changed = CONSOLE.replace(
            "==== ShutdownGame ====",
            "0.500000seconds (-1.000000fps)\n==== ShutdownGame ====")
        with self.assertRaisesRegex(
                VALIDATE.ValidationError, "exactly two"):
            VALIDATE.validate(changed, PROTON, "", "server")

    def test_arbitrary_bracket_prefix_is_rejected(self):
        changed = CONSOLE.replace(
            "0.728000 seconds", "[unrelated] 0.728000 seconds")
        with self.assertRaisesRegex(VALIDATE.ValidationError, "malformed"):
            VALIDATE.validate(changed, PROTON, "", "server")

    def test_missing_dll_marker_is_rejected(self):
        changed = CONSOLE.replace(
            r"Loaded game library from .\baseq2\gamex86_64.dll", "")
        with self.assertRaisesRegex(VALIDATE.ValidationError, "game library"):
            VALIDATE.validate(changed, PROTON, "", "server")

    def test_dll_backup_marker_is_rejected(self):
        changed = CONSOLE.replace("gamex86_64.dll", "gamex86_64.dll.bak")
        with self.assertRaisesRegex(VALIDATE.ValidationError, "game library"):
            VALIDATE.validate(changed, PROTON, "", "server")

    def test_shutdown_before_measurements_is_rejected(self):
        changed = CONSOLE.replace("==== ShutdownGame ====\n", "")
        changed = changed.replace(
            "0.728000 seconds (175.824158 fps)\n",
            "==== ShutdownGame ====\n0.728000 seconds (175.824158 fps)\n")
        with self.assertRaisesRegex(VALIDATE.ValidationError, "out of order"):
            VALIDATE.validate(changed, PROTON, "", "server")

    def test_extra_shutdown_with_trailing_space_is_rejected(self):
        changed = CONSOLE.replace(
            "Outer Base\n", "Outer Base\n==== ShutdownGame ====   \n")
        with self.assertRaisesRegex(
                VALIDATE.ValidationError, "ShutdownGame"):
            VALIDATE.validate(changed, PROTON, "", "server")

    def test_extra_shutdown_with_internal_space_is_rejected(self):
        changed = CONSOLE.replace(
            "Outer Base\n", "Outer Base\n====  ShutdownGame ====\n")
        with self.assertRaisesRegex(
                VALIDATE.ValidationError, "ShutdownGame"):
            VALIDATE.validate(changed, PROTON, "", "server")

    def test_extra_shutdown_split_across_lines_is_rejected(self):
        changed = CONSOLE.replace(
            "Outer Base\n", "Outer Base\n====\nShutdownGame ====\n")
        with self.assertRaisesRegex(
                VALIDATE.ValidationError, "ShutdownGame"):
            VALIDATE.validate(changed, PROTON, "", "server")


if __name__ == "__main__":
    unittest.main()
