"""用明確反例檢查案例涵蓋與結果判定；不在這裡重跑長時間 Gate。"""

import contextlib
import copy
import io
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time
import unittest
from unittest.mock import Mock, patch

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
import test_all as harness


class CatalogTests(unittest.TestCase):
    def setUp(self):
        self.catalog = harness.load_catalog()

    def test_all_required_variants_are_present_once(self):
        expected = {"smoke": 12, "scenario": 37, "crash": 46, "stress": 116,
                    "large": 1, "soak": 1, "sweep": 1}
        for suite, count in expected.items():
            self.assertEqual(len(harness.select_cases(self.catalog, [suite])), count)
        selected = harness.select_cases(self.catalog, ["smoke", "scenario", "crash", "stress"])
        self.assertEqual(len(selected), 199)
        self.assertEqual(len({case["id"] for case in selected}), 199)

    def test_chaos_uses_every_seed_and_both_modes_without_reduction(self):
        for scenario, mode in (("T035", "always"), ("T035c", "cond")):
            cases = [c for c in self.catalog["cases"] if c["scenario"] == scenario]
            self.assertEqual(len(cases), 50)
            seeds = []
            for case in cases:
                args = case["arguments"]
                seed = int(args[args.index("--chaos")+1])
                seeds.append(seed)
                self.assertEqual(args[args.index("--messages")+1], "200000")
                self.assertEqual(args[args.index("--capacity")+1], "2")
                self.assertEqual(args[args.index("--wait-slice-ms")+1], "5000")
                if seed % 2:
                    self.assertEqual(args[args.index("--batch")+1], "4")
                else:
                    self.assertNotIn("--batch", args)
                if mode == "cond":
                    self.assertEqual(args[args.index("--notify")+1], mode)
                self.assertIn("no_late_ready", case["checks"])
            self.assertEqual(sorted(seeds), list(range(1, 51)))

    def test_crash_points_and_controller_running_are_reachable(self):
        for scenario in ("T020", "T020c", "T021", "T021c"):
            cases = [c for c in self.catalog["cases"] if c["scenario"] == scenario]
            self.assertEqual(len(cases), 9)
            waits = [c for c in cases if "BEFORE_WAIT" in " ".join(c["arguments"])]
            self.assertEqual(len(waits), 1)
            self.assertIn("BEFORE_WAIT:1", " ".join(waits[0]["arguments"]))
            self.assertIn("--capacity", waits[0]["arguments"])
        running = next(c for c in self.catalog["cases"] if c["id"] == "T022-running")
        self.assertIn("--duration-s", running["arguments"])
        self.assertIn("controller:RUNNING:200", running["arguments"])

    def test_parallel_case_is_exactly_two_distinct_workloads(self):
        case = next(c for c in self.catalog["cases"] if c["id"] == "T015")
        self.assertEqual(len(case["parallel_arguments"]), 2)
        self.assertNotEqual(*case["parallel_arguments"])
        self.assertEqual(case["messages"], 200000)

    def test_unknown_and_wrong_outcome_checks_are_rejected(self):
        for check in ("typo_check", "parallel_overlap"):
            with self.subTest(check=check):
                case = {"id": "bad", "expected": "clean", "checks": [check]}
                with self.assertRaises(ValueError):
                    harness.check_expectations(case, {})
        changed = copy.deepcopy(self.catalog)
        changed["cases"][0]["checks"].append("typo_check")
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary)/"scenarios.json"
            path.write_text(json.dumps(changed))
            with self.assertRaises(ValueError):
                harness.load_catalog(path)

    def test_missing_variant_filter_is_not_successful_empty_work(self):
        with contextlib.redirect_stderr(io.StringIO()):
            with self.assertRaises(SystemExit) as caught:
                harness.main(["--suite", "scenario", "--case", "DOES_NOT_EXIST", "--list"])
        self.assertEqual(caught.exception.code, 2)


class ExpectationTests(unittest.TestCase):
    def check(self, checks, record):
        support = Mock()
        support.validate_clean.return_value = []
        with patch.object(harness, "support_module", return_value=support):
            return harness.check_expectations({"expected": "clean", "checks": checks}, record)

    def test_poll_and_late_ready_require_actual_zero_fields(self):
        workers = {"0": {role: {"futex_waits": 0, "futex_wakes": 0, "late_ready": 0}
                          for role in ("producer", "consumer")}}
        self.assertEqual(self.check(["no_futex", "no_late_ready"], {"workers": workers}), [])
        del workers["0"]["consumer"]["late_ready"]
        self.assertTrue(self.check(["no_late_ready"], {"workers": workers}))
        workers["0"]["producer"]["futex_waits"] = 1
        self.assertTrue(self.check(["no_futex"], {"workers": workers}))

    def test_measure_interval_and_timeout_are_checked_separately(self):
        consumer = {"op_timeouts": 1, "first_timeout_elapsed_ms": 1001,
                    "measure": {"count": 10, "t_start_ns": 1, "t_end_ns": 2000000001}}
        record = {"workers": {"0": {"consumer": consumer}}}
        self.assertEqual(self.check(["timeout_preserved", "measure_2_seconds"], record), [])
        consumer["first_timeout_elapsed_ms"] = 1400
        self.assertTrue(self.check(["timeout_preserved"], record))
        consumer["measure"]["t_end_ns"] = 1500000001
        self.assertTrue(self.check(["measure_2_seconds"], record))

    def test_signal_storm_requires_the_recorded_schedule(self):
        event = {"signals_sent": 200, "live_elapsed_seconds": 0.1,
                 "first_signal_elapsed_seconds": 0.6, "last_signal_elapsed_seconds": 2.59}
        self.assertEqual(self.check(["signal_storm_delivered"], {"event_evidence": event}), [])
        event["signals_sent"] = 199
        self.assertTrue(self.check(["signal_storm_delivered"], {"event_evidence": event}))

    def test_soak_requires_samples_stable_fds_and_no_continuous_pss_growth(self):
        def record(values):
            return {"samples": {role: [{"fd_count": 4, "pss_kb": value} for value in values]
                                for role in ("producer", "consumer")}}
        stable = record([100]*29)
        self.assertEqual(harness.validate_soak(stable), [])
        short = record([100]*19)
        self.assertTrue(harness.validate_soak(short))
        stable["samples"]["consumer"][20]["fd_count"] = 5
        self.assertTrue(harness.validate_soak(stable))
        self.assertTrue(harness.validate_soak(record(list(range(29)))))
        fluctuating = record([100]*14 + [101, 100, 101, 100, 101]*3)
        self.assertEqual(harness.validate_soak(fluctuating), [])

    def test_large_skip_is_resource_evidence_not_a_fake_pass(self):
        with patch.object(harness, "available_memory", return_value={"effective_available_bytes": 1}):
            result = harness.large_memory_check({"resource_check": "large_memory"})
        self.assertEqual(result["status"], "SKIPPED")
        self.assertIn("resource_evidence", result)
        self.assertIsNone(harness.large_memory_check({}))


class CoverageReportTests(unittest.TestCase):
    def test_filtered_success_is_marked_partial(self):
        with tempfile.TemporaryDirectory() as temporary:
            directory = Path(temporary)
            binary = directory/"fake"
            binary.write_text("")
            with patch.object(harness, "binary_path", return_value=binary), \
                 patch.object(harness, "run_case", return_value={"status": "PASS", "id": "selected"}), \
                 patch.object(harness.sys, "platform", "linux"), \
                 contextlib.redirect_stdout(io.StringIO()):
                code = harness.main(["--suite", "scenario", "--case", "T001*",
                                     "--output-dir", str(directory/"output")])
            report = json.loads((directory/"output/report.json").read_text())
            self.assertEqual(code, 0)
            self.assertFalse(report["complete_coverage"])
            self.assertEqual(report["counts"]["passed"], 3)

    def test_list_marks_filters_partial(self):
        stream = io.StringIO()
        with contextlib.redirect_stdout(stream):
            self.assertEqual(harness.main(["--suite", "scenario", "--case", "T001*", "--list"]), 0)
        self.assertFalse(json.loads(stream.getvalue())["complete_coverage"])

    def test_partial_sweep_cannot_satisfy_full_sweep_case(self):
        with tempfile.TemporaryDirectory() as temporary:
            directory = Path(temporary)
            (directory/"sweep").mkdir()
            report_path = directory/"sweep/report.json"
            process = Mock()
            process.wait.return_value = 0
            report_path.write_text(json.dumps({"status": "PASS", "complete_coverage": False}))
            with patch.object(harness.subprocess, "Popen", return_value=process):
                _, errors = harness.run_sweep("c", "release", directory, 10)
            self.assertTrue(errors)
            report_path.write_text(json.dumps({"status": "PASS", "complete_coverage": True}))
            with patch.object(harness.subprocess, "Popen", return_value=process):
                _, errors = harness.run_sweep("c", "release", directory, 10)
            self.assertEqual(errors, [])

    def test_sweep_timeout_uses_tree_cleanup_and_stays_a_failure(self):
        with tempfile.TemporaryDirectory() as temporary:
            process = Mock(pid=12345, returncode=-9)
            process.wait.side_effect = [subprocess.TimeoutExpired("sweep", 1), -9]
            with patch.object(harness.subprocess, "Popen", return_value=process), \
                 patch.object(harness, "kill_sweep_tree", return_value=[12345, 12346]) as cleanup:
                record, errors = harness.run_sweep("c", "release", Path(temporary), 1)
            cleanup.assert_called_once_with(12345)
            self.assertTrue(errors)
            self.assertTrue(record["timed_out"])
            self.assertEqual(record["cleanup_groups"], [12345, 12346])

    @unittest.skipUnless(sys.platform == "linux", "Linux process-group cleanup")
    def test_timeout_tree_cleanup_reaches_a_separate_descendant_group(self):
        with self.assertRaises(ValueError):
            harness.kill_sweep_tree(os.getpgrp())
        with tempfile.TemporaryDirectory() as temporary:
            marker = Path(temporary)/"child.pid"
            script = ("import pathlib,subprocess,sys,time; "
                      "child=subprocess.Popen([sys.executable,'-c','import time; time.sleep(60)'],start_new_session=True); "
                      "pathlib.Path(sys.argv[1]).write_text(str(child.pid)); time.sleep(60)")
            process = subprocess.Popen([sys.executable, "-c", script, str(marker)], start_new_session=True)
            child = None
            try:
                deadline = time.monotonic()+3
                while not marker.exists() and time.monotonic() < deadline:
                    time.sleep(0.005)
                self.assertTrue(marker.exists())
                child = int(marker.read_text())
                groups = harness.kill_sweep_tree(process.pid)
                process.wait(timeout=3)
                self.assertIn(process.pid, groups)
                self.assertIn(child, groups)
                deadline = time.monotonic()+2
                while Path(f"/proc/{child}").exists() and time.monotonic() < deadline:
                    time.sleep(0.005)
                self.assertFalse(Path(f"/proc/{child}").exists())
            finally:
                if process.poll() is None:
                    process.kill()
                    process.wait(timeout=3)
                if child is not None:
                    try:
                        os.kill(child, 9)
                    except ProcessLookupError:
                        pass


if __name__ == "__main__":
    unittest.main()
