"""掃描範圍與退出判定的單元測試；這些合成結果不是 C runtime 驗收。"""

from contextlib import redirect_stderr, redirect_stdout
import io
import json
from pathlib import Path
import signal
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
import sweep_syscalls as sweep


def record(exit_code=0, duration=0.1, **extra):
    result = {"exit": exit_code, "duration_seconds": duration, "timed_out": False,
              "errors": [], "command": ["/tmp/test engine", "run", "--messages", "200"],
              "controller": {"sys_calls": 2},
              "workers": {"0": {role: {"sys_calls": 2} for role in ("producer", "consumer")}}}
    result.update(extra)
    return result


class SamplingTests(unittest.TestCase):
    def test_small_counts_include_five_beyond_snapshot(self):
        self.assertEqual(sweep.sampled_targets(0), [1, 2, 3, 4, 5])
        self.assertEqual(sweep.sampled_targets(4), list(range(1, 10)))
        self.assertEqual(sweep.sampled_targets(600), list(range(1, 606)))

    def test_large_counts_cover_endpoints_without_duplicates(self):
        for counter in (601, 1200, 10**12, sweep.U64_MAX-5):
            with self.subTest(counter=counter):
                targets = sweep.sampled_targets(counter)
                self.assertEqual(len(targets), 600)
                self.assertEqual(targets[:300], list(range(1, 301)))
                self.assertEqual(targets[300], 301)
                self.assertEqual(targets[-1], counter+5)
                self.assertEqual(targets, sorted(set(targets)))
                steps = [b-a for a, b in zip(targets[300:], targets[301:])]
                self.assertLessEqual(max(steps)-min(steps), 1)

    def test_invalid_metadata_cannot_become_an_empty_successful_scan(self):
        for counter in (-1, 1.5, True, None, "20", sweep.U64_MAX-4):
            with self.subTest(counter=counter):
                with self.assertRaises(ValueError):
                    sweep.sampled_targets(counter)


class ClassificationTests(unittest.TestCase):
    def setUp(self):
        self.calls = []
        def clean(value, expected_count=None):
            self.calls.append(("clean", expected_count))
            return value.get("clean_errors", [])
        def aborted(value, reason=1):
            self.calls.append(("aborted", reason))
            return value.get("abort_errors", [])
        def controller(value):
            self.calls.append(("controller",))
            return value.get("controller_errors", [])
        self.support = (None, clean, aborted, controller)

    def test_zero_exit_still_requires_exact_clean_transfer(self):
        errors = sweep.classify_result(record(clean_errors=["Consumer count differs"]), "producer", self.support)
        self.assertEqual(errors, ["Consumer count differs"])
        self.assertEqual(self.calls, [("clean", 200)])

    def test_abort_accepts_any_reason_but_keeps_five_second_limit(self):
        self.assertEqual(sweep.classify_result(record(2, 4.999), "consumer", self.support), [])
        self.assertEqual(self.calls, [("aborted", None)])
        for duration in (5, 5.001, -1, None, float("nan"), float("inf"), True):
            with self.subTest(duration=duration):
                self.assertTrue(sweep.classify_result(record(2, duration), "consumer", self.support))

    def test_only_controller_sigkill_is_an_expected_negative_exit(self):
        self.assertEqual(sweep.classify_result(record(-signal.SIGKILL), "controller", self.support), [])
        self.assertEqual(self.calls, [("controller",)])
        for role, exit_code in (("producer", -signal.SIGKILL), ("consumer", 3),
                                ("controller", 4), ("controller", -signal.SIGSEGV), ("consumer", None)):
            with self.subTest(role=role, exit=exit_code):
                self.assertTrue(sweep.classify_result(record(exit_code), role, self.support))

    def test_timeout_and_common_errors_cannot_be_hidden_by_expected_exit(self):
        value = record(2, timed_out=True, errors=["Process survived cleanup"])
        self.assertEqual(sweep.classify_result(value, "consumer", self.support),
                         ["Process survived cleanup", "Outer timeout expired"])
        self.assertEqual(self.calls, [])


class SweepAggregationTests(unittest.TestCase):
    def test_bad_baseline_prevents_all_injection_runs(self):
        calls = []
        def execute(binary, arguments, out_dir, timeout):
            calls.append(arguments)
            return record()
        support = (execute, lambda value, **kwargs: ["Missing controller.json"],
                   lambda value, **kwargs: [], lambda value: [])
        with tempfile.TemporaryDirectory() as temporary, redirect_stderr(io.StringIO()), redirect_stdout(io.StringIO()):
            output = Path(temporary)
            result = sweep.run_sweep(Path("/unused/ipc-c"), output, support=support)
            saved = json.loads((output/"report.json").read_text())
        self.assertEqual(len(calls), 1)
        self.assertEqual(result["status"], "FAIL")
        self.assertEqual(saved["tests"], {"passed": 0, "failed": 1, "skipped": []})
        self.assertEqual(saved["cases"], [])

    def test_unexpected_exit_preserves_first_failure_and_reproduction(self):
        calls = []
        def execute(binary, arguments, out_dir, timeout):
            calls.append(arguments)
            return record(4 if "--crash-at-syscall" in arguments else 0)
        support = (execute, lambda value, **kwargs: [], lambda value, **kwargs: [], lambda value: [])
        error_output = io.StringIO()
        with tempfile.TemporaryDirectory() as temporary, redirect_stderr(error_output), redirect_stdout(io.StringIO()):
            result = sweep.run_sweep(Path("/unused/ipc-c"), Path(temporary), support=support)
        self.assertEqual(len(calls), 2)
        self.assertEqual(result["status"], "FAIL")
        self.assertEqual(result["cases"][0]["record"]["exit"], 4)
        self.assertIn("REPRODUCE '/tmp/test engine'", error_output.getvalue())

    def test_empty_or_invalid_api_selections_do_not_become_successful_scans(self):
        for options in ({"targets": []}, {"modes": ()}, {"roles": ()}, {"targets": [False]},
                        {"targets": [0]}, {"modes": ("unknown",)}, {"roles": ("producer", "producer")}):
            with self.subTest(options=options), tempfile.TemporaryDirectory() as temporary:
                with self.assertRaises(ValueError):
                    sweep.run_sweep(Path("/unused/ipc-c"), Path(temporary), **options)

    def test_debug_target_override_is_not_reported_as_full_coverage(self):
        calls = []
        def execute(binary, arguments, out_dir, timeout):
            calls.append((arguments, timeout))
            return record()
        support = (execute, lambda value, **kwargs: [], lambda value, **kwargs: [], lambda value: [])
        with tempfile.TemporaryDirectory() as temporary, redirect_stdout(io.StringIO()):
            result = sweep.run_sweep(Path("/unused/ipc-c"), Path(temporary), targets=[2, 4], support=support)
        self.assertEqual(result["status"], "PASS")
        self.assertFalse(result["complete_coverage"])
        self.assertEqual(result["tests"], {"passed": 12, "failed": 0, "skipped": []})
        self.assertEqual(len(calls), 14)
        for mode in sweep.MODES:
            self.assertEqual(result["baselines"][mode]["targets"],
                             dict.fromkeys(sweep.ROLES, [2, 4]))


if __name__ == "__main__":
    unittest.main()
