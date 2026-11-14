"""以小型替身程序檢查 harness 的失敗路徑，避免清理動作遮住原始結果。"""

import json
from copy import deepcopy
import os
from pathlib import Path
import signal
import sys
import tempfile
import time
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
import ipc_test_support as support


@unittest.skipUnless(sys.platform == "linux", "Process group tests require Linux")
class ProcessSupportTests(unittest.TestCase):
    def fake(self, directory, body):
        path = directory / "fake-engine.py"
        path.write_text("#!/usr/bin/python3\n"
                        "import json,os,signal,sys,time\nfrom pathlib import Path\n"
                        "out=Path(sys.argv[sys.argv.index('--out-dir')+1])\n" + body,
                        encoding="utf-8")
        path.chmod(0o700)
        return path

    def cleanup_child(self, out):
        child_file = out / "child.pid"
        if not child_file.exists():
            return
        pid = int(child_file.read_text())
        try:
            os.kill(pid, signal.SIGKILL)
        except ProcessLookupError:
            pass
        deadline = time.monotonic()+2
        while Path(f"/proc/{pid}").exists() and time.monotonic()<deadline:
            time.sleep(0.005)

    def child_body(self, parent_finish):
        return ("pid=os.fork()\n"
                "if pid==0:\n    time.sleep(60)\n    os._exit(0)\n"
                "(out/'child.pid').write_text(str(pid))\n"
                "(out/'live.json').write_text(json.dumps({'controller_pid':os.getpid(),"
                "'producer_pid':pid,'consumer_pid':pid}))\n" + parent_finish)

    def test_zero_exit_with_no_statistics_is_not_clean(self):
        with tempfile.TemporaryDirectory() as temporary:
            directory = Path(temporary)
            fake = self.fake(directory, "print('fake engine completed')\n")
            result = support.execute_case(fake, ["--messages", "1"], directory/"out", timeout=1)
            self.assertEqual(result["exit"], 0)
            self.assertTrue(support.validate_clean(result, expected_count=1))
            self.assertEqual(Path(result["stdout"]).read_text().strip(), "fake engine completed")
            self.assertTrue((directory/"out/result.json").is_file())

    def test_timeout_kills_the_process_group_and_remains_failure(self):
        with tempfile.TemporaryDirectory() as temporary:
            directory = Path(temporary)
            out = directory/"out"
            fake = self.fake(directory, self.child_body("time.sleep(60)\n"))
            try:
                result = support.execute_case(fake, [], out, timeout=0.1)
                pid = int((out/"child.pid").read_text())
                self.assertTrue(result["timed_out"])
                self.assertEqual(result["exit"], -signal.SIGKILL)
                self.assertIn("sigkill", result["cleanup"])
                self.assertFalse(Path(f"/proc/{pid}").exists())
                self.assertTrue(support.validate_clean(result))
                self.assertTrue(support.validate_controller_crash(result))
            finally:
                self.cleanup_child(out)

    def test_survivor_after_zero_exit_is_recorded_before_cleanup(self):
        with tempfile.TemporaryDirectory() as temporary:
            directory = Path(temporary)
            out = directory/"out"
            fake = self.fake(directory, self.child_body("sys.exit(0)\n"))
            try:
                result = support.execute_case(fake, [], out, timeout=1)
                self.assertEqual(result["exit"], 0)
                self.assertTrue(any(result["process_presence"].values()))
                self.assertIn("survivors_detected", result["cleanup"])
                self.assertTrue(any("survived" in value.lower() for value in support.validate_clean(result)))
                saved = json.loads((out/"result.json").read_text())
                self.assertTrue(any(saved["process_presence"].values()))
            finally:
                self.cleanup_child(out)

    def test_controller_sigkill_with_survivor_is_not_an_expected_success(self):
        with tempfile.TemporaryDirectory() as temporary:
            directory = Path(temporary)
            out = directory/"out"
            fake = self.fake(directory, self.child_body("os.kill(os.getpid(),signal.SIGKILL)\n"))
            try:
                result = support.execute_case(fake, [], out, timeout=1)
                self.assertEqual(result["exit"], -signal.SIGKILL)
                self.assertTrue(any(result["process_presence"].values()))
                self.assertTrue(support.validate_controller_crash(result))
                self.assertIn("survivors_detected", result["cleanup"])
            finally:
                self.cleanup_child(out)

    def test_survivor_before_live_file_is_detected_by_process_group(self):
        with tempfile.TemporaryDirectory() as temporary:
            directory = Path(temporary)
            out = directory/"out"
            body = ("pid=os.fork()\n"
                    "if pid==0:\n    time.sleep(60)\n    os._exit(0)\n"
                    "(out/'child.pid').write_text(str(pid))\nsys.exit(0)\n")
            fake = self.fake(directory, body)
            try:
                result = support.execute_case(fake, [], out, timeout=1)
                pid = int((out/"child.pid").read_text())
                self.assertIsNone(result["live"])
                self.assertIn(pid, result["group_members_after_controller_exit"])
                self.assertTrue(result["process_presence"][str(pid)])
                self.assertTrue(support.validate_clean(result))
                saved = json.loads((out/"result.json").read_text())
                self.assertTrue(saved["process_presence"][str(pid)])
            finally:
                self.cleanup_child(out)

    def test_non_object_json_is_a_recorded_failure_not_a_checker_crash(self):
        with tempfile.TemporaryDirectory() as temporary:
            directory = Path(temporary)
            fake = self.fake(directory, "(out/'live.json').write_text('[1]')\n"
                             "(out/'controller.json').write_text('[2]')\n")
            result = support.execute_case(fake, [], directory/"out", timeout=1)
            self.assertEqual(result["exit"], 0)
            self.assertTrue(support.validate_clean(result))
            self.assertTrue((directory/"out/result.json").is_file())

    def test_signal_event_does_not_trust_a_negative_pid_from_live_json(self):
        with tempfile.TemporaryDirectory() as temporary:
            directory = Path(temporary)
            fake = self.fake(directory,
                             "(out/'live.json').write_text(json.dumps({'controller_pid':os.getpid(),"
                             "'producer_pid':-1,'consumer_pid':-1}))\ntime.sleep(0.7)\n")
            # 即使 guard 退化也不真的發送危險的負 PID signal；呼叫本身便算測試失敗。
            with patch.object(support.os, "kill") as kill:
                result = support.execute_case(fake, [], directory/"out", timeout=2,
                                              event="signal_storm")
            kill.assert_not_called()
            self.assertEqual(result["event_evidence"]["signals_sent"], 0)
            self.assertTrue(any("PID" in error for error in result["errors"]))


class ResultValidationTests(unittest.TestCase):
    def clean_record(self):
        """從已追蹤的統計樣本出發，僅用來驗證判定器，不重跑舊 session。"""
        directory = ROOT/"reports/phase-4/verified/p4a"
        capture = ROOT/"reports/phase-4/verified/gate-a"
        metadata = json.loads((capture/"result.json").read_text())
        live = json.loads((directory/"live.json").read_text())
        return {"exit": 0, "duration_seconds": metadata["duration_seconds"], "errors": [],
                "artifact_errors": [], "timed_out": False, "cleanup": "not_needed",
                "controller_pid": live["controller_pid"], "live": live,
                "controller": json.loads((directory/"controller.json").read_text()),
                "workers": {"0": {role: json.loads((directory/f"{role}.s0.json").read_text())
                                    for role in ("producer", "consumer")}},
                "command": metadata["argv"], "out_dir": str(directory),
                "stdout": str(capture/"stdout.bin"), "stderr": str(capture/"stderr.bin"),
                "process_presence": {str(live[key]): False for key in ("producer_pid", "consumer_pid")}}

    def aborted_record(self):
        record = self.clean_record()
        directory = ROOT/"reports/phase-4/verified/p4d"
        record.update(exit=2, controller=json.loads((directory/"controller.json").read_text()),
                      live=json.loads((directory/"live.json").read_text()))
        return record

    def test_tracked_clean_statistics_are_a_valid_checker_fixture(self):
        self.assertEqual(support.validate_clean(self.clean_record(), expected_count=100000), [])

    def test_missing_abort_fd_counts_are_not_equal_measurements(self):
        record = self.aborted_record()
        record["controller"].pop("fds_at_start")
        record["controller"].pop("fds_at_end")
        self.assertTrue(support.validate_aborted(record))

    def test_requested_sessions_cannot_disappear_from_aborted_report(self):
        record = self.aborted_record()
        record["command"] += ["--sessions", "3"]
        self.assertTrue(support.validate_aborted(record))

    def test_boolean_verification_counter_is_not_an_integer_measurement(self):
        record = self.clean_record()
        record["workers"]["0"]["consumer"]["verify"]["corrupt"] = False
        self.assertTrue(support.validate_clean(record))

    def test_histogram_requires_unique_bounded_integer_buckets(self):
        base = self.clean_record()
        base["command"] += ["--latency"]
        consumer = base["workers"]["0"]["consumer"]
        count = consumer["measure"]["count"]
        consumer["latency_hist"] = [[1, count]]
        consumer["latency_hist_after_wait"] = []
        self.assertEqual(support.validate_clean(base), [])
        for histogram in ([[1, 2], [1, count]], [[496, count]], [[-1, count]],
                          [[True, count]], [[1, float(count)]], [[1, -count]]):
            with self.subTest(histogram=histogram):
                record = deepcopy(base)
                record["workers"]["0"]["consumer"]["latency_hist"] = histogram
                self.assertTrue(support.validate_clean(record))

    def test_malformed_nested_json_returns_errors(self):
        for change in (lambda r: r["controller"].update(sessions=[1]),
                       lambda r: r["controller"]["sessions"][0].update(producer=[]),
                       lambda r: r["workers"]["0"]["consumer"].update(verify=[]),
                       lambda r: r["workers"]["0"]["consumer"].update(measure=[])):
            record = self.clean_record()
            change(record)
            with self.subTest(record=record):
                self.assertTrue(support.validate_clean(record))


if __name__ == "__main__":
    unittest.main()
