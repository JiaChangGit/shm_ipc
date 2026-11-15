"""以小型替身程序檢查 harness 的失敗路徑，避免清理動作遮住原始結果。"""

import json
from copy import deepcopy
import errno
import os
from pathlib import Path
import signal
import sys
import tempfile
import time
import unittest
from unittest.mock import Mock, patch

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


class SoakSamplingTests(unittest.TestCase):
    def execute_at(self, elapsed, arguments=None, sample_error=None,
                   live_elapsed=0.0, earlier_moments=()):
        """Controller 在取樣時仍存活；假時鐘不需要等待實際的 300 秒。"""
        current = {"time": 0.0}
        moments = iter((live_elapsed, *earlier_moments, elapsed))
        process = Mock(pid=999999991)

        def poll():
            moment = next(moments, None)
            if moment is None:
                return 0
            current["time"] = moment
            return None

        process.poll.side_effect = poll
        process.wait.return_value = 0
        clock = Mock()
        clock.monotonic.side_effect = lambda: current["time"]
        live = {"controller_pid": process.pid,
                "producer_pid": 999999992, "consumer_pid": 999999993}

        def artifact(path):
            return live if path.name == "live.json" else {"sessions": []}

        def sample(pid, observed):
            if sample_error is not None:
                raise sample_error
            return {"pid": pid, "elapsed_seconds": observed, "fd_count": 4, "pss_kb": 100}

        with tempfile.TemporaryDirectory() as temporary, \
                patch.object(support, "time", clock), \
                patch.object(support.subprocess, "Popen", return_value=process), \
                patch.object(support, "_json_file", side_effect=artifact), \
                patch.object(support, "_owned_worker", side_effect=lambda pid, group: pid), \
                patch.object(support, "_group_members", return_value=set()), \
                patch.object(support, "_worker_sample", side_effect=sample) as sampling:
            result = support.execute_case(Path(temporary)/"fake-engine",
                                          arguments or ["--duration-s", "300"],
                                          Path(temporary)/"out", timeout=400, event="soak")
        self.assertEqual(result["exit"], 0)
        self.assertFalse(result["timed_out"])
        return result, sampling

    def test_soak_samples_before_the_workload_deadline(self):
        result, sampling = self.execute_at(299.999)
        self.assertEqual(sampling.call_count, 2)
        self.assertEqual(result["errors"], [])
        for role in ("producer", "consumer"):
            self.assertEqual(result["samples"][role][0]["elapsed_seconds"], 299.999)

    def test_soak_does_not_sample_at_or_after_the_workload_deadline(self):
        for elapsed in (300.0, 300.006):
            with self.subTest(elapsed=elapsed):
                result, sampling = self.execute_at(
                    elapsed, sample_error=ProcessLookupError(errno.ESRCH, "No such process"))
                sampling.assert_not_called()
                self.assertEqual(result["errors"], [])
                self.assertEqual(result["samples"], {"producer": [], "consumer": []})

    def test_soak_cutoff_includes_warmup(self):
        arguments = ["--duration-s", "300", "--warmup-s", "20"]
        result, sampling = self.execute_at(319.999, arguments)
        self.assertEqual(sampling.call_count, 2)
        self.assertEqual(result["errors"], [])
        result, sampling = self.execute_at(320.0, arguments)
        sampling.assert_not_called()
        self.assertEqual(result["errors"], [])

    def test_soak_cutoff_uses_start_time_even_if_live_is_observed_later(self):
        result, sampling = self.execute_at(300.0, live_elapsed=0.25)
        sampling.assert_not_called()
        self.assertEqual(result["errors"], [])

    def test_soak_keeps_the_ten_second_sampling_cadence(self):
        result, sampling = self.execute_at(
            300.0, earlier_moments=(9.999, 10.0, 19.999, 20.0, 29.999, 30.0))
        self.assertEqual(sampling.call_count, 6)
        self.assertEqual(result["errors"], [])
        for role in ("producer", "consumer"):
            self.assertEqual([sample["elapsed_seconds"] for sample in result["samples"][role]],
                             [10.0, 20.0, 30.0])

    def test_soak_sample_failure_before_cutoff_remains_a_failure(self):
        result, sampling = self.execute_at(
            299.999, sample_error=ProcessLookupError(errno.ESRCH, "No such process"))
        self.assertEqual(sampling.call_count, 2)
        self.assertEqual(len(result["errors"]), 2)
        self.assertTrue(all("Cannot sample" in error for error in result["errors"]))
        self.assertTrue(support.validate_clean(result))

    def test_soak_requires_a_positive_finite_duration_and_nonnegative_finite_warmup(self):
        invalid = ([], ["--duration-s"], ["--duration-s", "0"],
                   ["--duration-s", "-1"], ["--duration-s", "nan"],
                   ["--duration-s", "inf"], ["--duration-s", "bad"],
                   ["--duration-s", "300", "--warmup-s", "-1"],
                   ["--duration-s", "300", "--warmup-s", "nan"],
                   ["--duration-s", "300", "--warmup-s", "inf"],
                   ["--duration-s", "1e308", "--warmup-s", "1e308"])
        for arguments in invalid:
            with self.subTest(arguments=arguments), tempfile.TemporaryDirectory() as temporary, \
                    patch.object(support.subprocess, "Popen") as process:
                with self.assertRaises(ValueError):
                    support.execute_case(Path(temporary)/"fake-engine", arguments,
                                         Path(temporary)/"out", timeout=400, event="soak")
                process.assert_not_called()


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
