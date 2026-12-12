"""互通案例要沿用原案例的條件，並證明兩端真的是指定的 engine；這裡不啟動 engine。"""

import contextlib
import copy
import io
import json
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import Mock, patch

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT/"scripts"))
import test_all as harness

BASES = ["T003", "T003c", "T004", "T004c", "T017-batch8", "T017c-batch8",
         "T021-before_head_release-1000", "T021c-before_head_release-1000"]
PAIRS = [("c", "c"), ("c", "cpp"), ("cpp", "c"), ("cpp", "cpp")]


def quiet_main(arguments):
    stdout, stderr = io.StringIO(), io.StringIO()
    with contextlib.redirect_stdout(stdout), contextlib.redirect_stderr(stderr):
        try:
            code = harness.main(arguments)
        except SystemExit as stopped:
            code = stopped.code
    return code, stdout.getvalue(), stderr.getvalue()


class MatrixTests(unittest.TestCase):
    def setUp(self):
        self.catalog = harness.load_catalog()
        self.cases = harness.select_cases(self.catalog, ["interop"])

    def test_every_ordered_pair_runs_every_base_case_once(self):
        self.assertEqual(len(self.cases), 32)
        self.assertEqual(len({case["id"] for case in self.cases}), 32)
        self.assertEqual({(c["producer_engine"], c["consumer_engine"], c["base_case"]) for c in self.cases},
                         {(p, c, base) for p, c in PAIRS for base in BASES})

    def test_a_case_keeps_the_conditions_of_its_base(self):
        base = {case["id"]: case for case in self.catalog["cases"]}
        for case in self.cases:
            original = base[case["base_case"]]
            with self.subTest(case=case["id"]):
                for key in ("arguments", "expected", "timeout_seconds", "messages", "reason", "crash_role"):
                    self.assertEqual(case.get(key), original.get(key))
                self.assertEqual(case["checks"], [*original["checks"], "interop_engines", "woken_by_peer"])
                self.assertEqual(case["scenario"], "T040")

    def test_the_base_cases_stay_in_their_own_suites_only(self):
        # 互通案例由原案例展開，原本各 suite 的數量不能因此改變。
        self.assertEqual(len(self.catalog["cases"]), 202)
        for case in self.catalog["cases"]:
            self.assertNotIn("interop", case["suites"])

    def test_a_filter_selects_one_direction(self):
        selected = harness.select_cases(self.catalog, ["interop"], ["T040-c-cpp-*"])
        self.assertEqual(len(selected), 8)
        self.assertEqual({(c["producer_engine"], c["consumer_engine"]) for c in selected}, {("c", "cpp")})

    def test_a_broken_matrix_is_refused(self):
        def changed(**values):
            document = copy.deepcopy(json.loads(harness.CATALOG.read_text(encoding="utf-8")))
            document["interop"].update(values)
            return document
        broken = {
            "unknown engine": changed(pairs=[["c", "rust"]]),
            "pair of one": changed(pairs=[["c"]]),
            "repeated pair": changed(pairs=[["c", "cpp"], ["c", "cpp"]]),
            "no pairs": changed(pairs=[]),
            "unknown case": changed(cases=["T003", "T999"]),
            "repeated case": changed(cases=["T003", "T003"]),
            "case without a single run": changed(cases=["T015"]),
        }
        with tempfile.TemporaryDirectory() as temporary:
            for name, document in broken.items():
                path = Path(temporary)/"scenarios.json"
                path.write_text(json.dumps(document), encoding="utf-8")
                with self.subTest(name=name), self.assertRaises(ValueError):
                    harness.load_catalog(path)


class RunTests(unittest.TestCase):
    def setUp(self):
        self.catalog = harness.load_catalog()

    def case(self, identifier):
        return next(c for c in harness.select_cases(self.catalog, ["interop"]) if c["id"] == identifier)

    def test_the_controller_is_the_producers_engine_and_both_programs_are_named(self):
        case = self.case("T040-cpp-c-T003")
        support = Mock()
        support.execute_case.return_value = {}
        support.validate_clean.return_value = []
        with tempfile.TemporaryDirectory() as temporary, \
                patch.object(harness, "support_module", return_value=support):
            harness.run_case(case, "cpp", "release", Path(temporary)/"run", self.catalog["defaults"])
        binary, arguments = support.execute_case.call_args.args[:2]
        c, cpp = (harness.binary_path(engine, "release") for engine in ("c", "cpp"))
        self.assertEqual(binary, cpp)
        self.assertEqual(arguments, [*self.catalog["defaults"], *case["arguments"],
                                     "--producer-exe", str(cpp), "--consumer-exe", str(c)])

    def record(self, producer, consumer, controller=None, crashed=False):
        paths = {role: str(harness.binary_path(engine, "release"))
                 for role, engine in (("producer", producer), ("consumer", consumer))}
        session = {role: {"exe": path, "exit_kind": "exit", "signal": 0} for role, path in paths.items()}
        workers = {"producer": {"engine": producer}, "consumer": {"engine": consumer}}
        if crashed:
            session["consumer"].update(exit_kind="signal", signal=9)
            del workers["consumer"]
        return {"controller": {"engine": controller or producer, "sessions": [session]}, "workers": {"0": workers}}

    def errors(self, case, record):
        return harness.interop_errors(case, record, "release")

    def test_the_named_engines_are_accepted(self):
        for producer, consumer in PAIRS:
            case = self.case(f"T040-{producer}-{consumer}-T003")
            self.assertEqual(self.errors(case, self.record(producer, consumer)), [])
            crash = self.case(f"T040-{producer}-{consumer}-T021-before_head_release-1000")
            self.assertEqual(self.errors(crash, self.record(producer, consumer, crashed=True)), [])

    def test_the_same_engine_twice_does_not_count_as_interop(self):
        case = self.case("T040-c-cpp-T003")
        self.assertTrue(self.errors(case, self.record("c", "c")))
        # 統計檔說是 cpp、實際啟動的路徑卻是 C：兩種證據要一致。
        record = self.record("c", "c")
        record["workers"]["0"]["consumer"]["engine"] = "cpp"
        self.assertTrue(self.errors(case, record))
        record = self.record("c", "cpp")
        record["workers"]["0"]["consumer"]["engine"] = "c"
        self.assertTrue(self.errors(case, record))

    def test_the_controller_must_be_the_producers_engine(self):
        self.assertTrue(self.errors(self.case("T040-c-cpp-T003"), self.record("c", "cpp", controller="cpp")))

    def test_only_the_killed_worker_may_lack_statistics(self):
        case = self.case("T040-c-cpp-T003")
        record = self.record("c", "cpp")
        del record["workers"]["0"]["consumer"]
        self.assertTrue(self.errors(case, record))
        crash = self.case("T040-c-cpp-T021-before_head_release-1000")
        record = self.record("c", "cpp", crashed=True)
        del record["workers"]["0"]["producer"]
        self.assertTrue(self.errors(crash, record))

    def test_a_record_without_a_controller_report_is_an_error_not_a_crash(self):
        case = self.case("T040-c-cpp-T003")
        for record in ({}, {"controller": None}, {"controller": {"sessions": []}},
                       {"controller": {"engine": "c", "sessions": ["bad"]}}):
            self.assertTrue(self.errors(case, record))


class WakeTests(unittest.TestCase):
    """D010：通知送錯欄位時，50 ms 切片仍會讓傳輸完成；要看等待是怎麼結束的。"""

    def errors(self, expected="clean", **workers):
        record = {"workers": {"0": {role: dict(zip(("futex_waits", "slice_timeouts"), counts))
                                    for role, counts in workers.items()}}}
        return harness.wake_errors({"expected": expected, "crash_role": "consumer"}, record)

    def test_waits_that_the_peer_ended_are_accepted(self):
        # 實測的正常值：互通 32 案的 slice_timeouts 全部是 0，等待次數從 0 到約兩萬。
        self.assertEqual(self.errors(producer=(19936, 0), consumer=(0, 0)), [])
        self.assertEqual(self.errors("aborted", producer=(3, 0)), [])

    def test_waits_that_only_the_slice_ended_are_refused(self):
        # 在 C++ 副本對調兩個 epoch、或兩個 waiters 之後的實測值；原案例的判定全部通過。
        for producer, consumer in (((155, 155), (156, 155)), ((354, 354), (284, 283)), ((74, 74), (75, 74))):
            self.assertEqual(len(self.errors(producer=producer, consumer=consumer)), 2)
        self.assertEqual(len(self.errors("aborted", producer=(6, 5))), 1)
        self.assertEqual(len(self.errors(producer=(155, 155), consumer=(500, 0))), 1)

    def test_a_single_system_pause_is_not_a_lost_wakeup(self):
        # 逾時後資料已就緒也可能只是排程停頓（D009），單獨一次不能判失敗。
        self.assertEqual(self.errors(producer=(1, 1), consumer=(3, 1)), [])
        self.assertEqual(self.errors(producer=(40, 5), consumer=(0, 0)), [])

    def test_missing_counters_are_an_error_except_for_the_killed_worker(self):
        self.assertTrue(self.errors(producer=(3, 0)))
        self.assertTrue(self.errors("aborted", consumer=(3, 0)))
        record = {"workers": {"0": {"producer": {"futex_waits": 3}, "consumer": {"futex_waits": 3, "slice_timeouts": "0"}}}}
        self.assertEqual(len(harness.wake_errors({"expected": "clean"}, record)), 2)


class CommandTests(unittest.TestCase):
    def test_the_list_is_complete_and_names_both_engines(self):
        code, stdout, _ = quiet_main(["--suite", "interop", "--list"])
        listed = json.loads(stdout)
        self.assertEqual((code, listed["count"], listed["complete_coverage"]), (0, 32, True))

    def test_interop_stands_alone_and_chooses_its_own_engines(self):
        for arguments in (["--suite", "interop,smoke"], ["--suite", "interop", "--engine", "c"],
                          ["--suite", "interop", "--resume-from", "x"]):
            with self.subTest(arguments=arguments):
                code, stdout, stderr = quiet_main([*arguments, "--list"])
                self.assertEqual((code, stdout), (2, ""))
                self.assertIn("interop", stderr)

    def run_with(self, existing, result=None):
        """existing：有哪些 engine 的執行檔。"""
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            for engine in existing:
                (root/engine).write_text("")
            with patch.object(harness, "binary_path", side_effect=lambda engine, preset: root/engine), \
                    patch.object(harness.sys, "platform", "linux"), \
                    patch.object(harness, "run_case", side_effect=result) as run:
                code, stdout, stderr = quiet_main(["--suite", "interop", "--output-dir", str(root/"output")])
            report = root/"output/report.json"
            return code, stdout, stderr, run, json.loads(report.read_text()) if report.is_file() else None

    def test_one_missing_engine_blocks_the_whole_suite(self):
        code, stdout, _, run, report = self.run_with(["c"])
        self.assertEqual((code, json.loads(stdout)["status"], report), (2, "BLOCKED", None))
        run.assert_not_called()

    def test_all_32_cases_run_with_the_producers_engine(self):
        seen = []
        def passed(case, engine, preset, directory, defaults):
            seen.append((case["id"], engine, directory))
            return {"id": case["id"], "status": "PASS"}
        code, _, _, _, report = self.run_with(["c", "cpp"], passed)
        self.assertEqual((code, report["status"], report["engine"], report["counts"]["passed"]),
                         (0, "PASS", "interop", 32))
        self.assertTrue(all(identifier.split("-")[1] == engine for identifier, engine, _ in seen))
        self.assertEqual(len({directory for _, _, directory in seen}), 32)
        self.assertEqual({(c["producer_engine"], c["consumer_engine"]) for c in report["cases"]}, set(PAIRS))

    def test_one_failure_fails_the_suite_and_prints_a_command_that_repeats_it(self):
        def one_fails(case, engine, preset, directory, defaults):
            failed = case["id"] == "T040-cpp-c-T004"
            return {"id": case["id"], "status": "FAIL" if failed else "PASS", "errors": ["planted"] if failed else []}
        code, _, stderr, _, report = self.run_with(["c", "cpp"], one_fails)
        self.assertEqual((code, report["status"], report["counts"]["failed"]), (1, "FAIL", 1))
        repro = next(line for line in stderr.splitlines() if line.startswith("REPRO:"))
        self.assertIn("--suite interop --case T040-cpp-c-T004", repro)
        self.assertNotIn("--engine", repro)


if __name__ == "__main__":
    unittest.main()
