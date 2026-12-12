"""量測工具的測試：固定的計畫、不重跑、壞樣本要標成 INVALID、報告能逐位元組重生。"""

import contextlib
import copy
import csv
import io
import json
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT/"scripts"))
import analyze_results as analysis
import bench_all as bench

AFFINITY = {"producer": 2, "consumer": 4, "harness": [0, 1, 6, 7]}
ENVIRONMENT = {"commit": "a"*40, "modified_sources": [], "affinity": AFFINITY,
               "kernel": "6.0-test", "cpu_model": "Test CPU", "logical_cpus": 8, "physical_cores": 4,
               "memory_total_bytes": 8 << 30, "wsl": True,
               "engines": {engine: {"compiler": f"{engine} 1.0", "flags": ["-O3"], "sha256": "0"*64}
                           for engine in ("c", "cpp")}}
HOST = {"load_before": [0.1, 0.1, 0.1], "load_after": [0.5, 0.2, 0.1], "other_cpu_seconds": 0.25}


def record(planned, per_second=1_000_000):
    """一筆完整而且有效的 execute_case 紀錄；各測試再改壞其中一處。"""
    workload, engine = planned["workload"], planned["engine"]
    payload = 4096 if workload == "B3" else 64
    measured, total = per_second*5, per_second*6
    def worker(role):
        return {"engine": engine, "role": role, "status": "OK", "count": total, "bytes": total*payload,
                "first_seq": 0, "last_seq": total-1, "futex_waits": 10, "futex_wakes": total,
                "slice_timeouts": 0, "rate_lag": total//2 if workload == "B8" and role == "producer" else 0,
                "verify": {"gaps": 0, "dups": 0, "corrupt": 0, "len_errors": 0}, "ts_negative": 0,
                "measure": ({"count": measured, "bytes": measured*payload, "t_start_ns": 10**9, "t_end_ns": 6*10**9}
                            if role == "consumer" else {"count": 0, "bytes": 0, "t_start_ns": 0, "t_end_ns": 0}),
                "latency_hist": [], "latency_hist_after_wait": []}
    workers = {role: worker(role) for role in ("producer", "consumer")}
    if workload == "B8":
        # bucket 63 是 960..1023 ns；bucket 100 是 24576..26623 ns。
        workers["consumer"]["latency_hist"] = [[63, measured-measured//100], [100, measured//100]]
    process = {"exit_kind": "exit", "exit_code": 0, "signal": 0, "utime_us": 3_000_000, "stime_us": 3_000_000}
    binary = f"/elsewhere/build/{engine}/release/ipc-{engine}"
    return {"command": [binary, "run", *bench.arguments(workload, AFFINITY), "--out-dir", f"/elsewhere/{planned['directory']}"],
            "exit": 0, "timed_out": False, "errors": [], "process_presence": {"10": False, "11": False},
            "live": {"controller_pid": 9, "producer_pid": 10, "consumer_pid": 11},
            "controller": {"engine": engine, "fds_at_start": 4, "fds_at_end": 4, "sessions": [{
                "index": 0, "result": "OK", "abort_reason": 0, "initial_position": 0,
                "head_final": total, "tail_final": total,
                "producer": {**process, "pid": 10}, "consumer": {**process, "pid": 11}}]},
            "workers": {"0": workers}}


def write_results(directory, change=None, speeds=None):
    """change(planned, record)：回傳 None 表示這一次沒有留下結果。"""
    directory.mkdir(parents=True, exist_ok=True)
    runs = []
    for planned in bench.plan():
        speed = (speeds or {}).get((planned["workload"], planned["engine"], planned["round"]), 1_000_000)
        data = record(planned, speed)
        if change is not None:
            data = change(planned, data)
        runs.append({**planned, "host": HOST})
        if data is not None:
            folder = directory/planned["directory"]
            folder.mkdir()
            (folder/"result.json").write_text(json.dumps(data))
    manifest = {"schema_version": 1, "profile": "showcase", "run_id": "20260101T000000Z", "complete": True,
                "environment": copy.deepcopy(ENVIRONMENT), "runs": runs}
    (directory/"manifest.json").write_text(json.dumps(manifest))
    return manifest


class PlanTests(unittest.TestCase):
    def test_24_runs_three_of_each_pair(self):
        plan = bench.plan()
        self.assertEqual(len(plan), 24)
        self.assertEqual([run["index"] for run in plan], list(range(1, 25)))
        counts = {}
        for run in plan:
            counts[run["workload"], run["engine"]] = counts.get((run["workload"], run["engine"]), 0)+1
        self.assertEqual(counts, {(w, e): 3 for w in ("B1", "B3", "B4", "B8") for e in ("c", "cpp")})
        self.assertEqual(len({run["directory"] for run in plan}), 24)

    def test_each_round_swaps_which_engine_goes_first(self):
        first = {}
        for run in bench.plan():
            first.setdefault((run["round"], run["workload"]), run["engine"])
        for workload in ("B1", "B3", "B4", "B8"):
            self.assertEqual([first[r, workload] for r in (1, 2, 3)], ["c", "cpp", "c"])

    def test_arguments_are_the_ones_of_the_specification(self):
        common = ["--capacity", "1024", "--profile", "perf", "--api", "copy", "--batch", "1", "--spin", "0",
                  "--warmup-s", "1", "--duration-s", "5"]
        extra = {"B1": ["--max-payload", "64", "--notify", "always"],
                 "B3": ["--max-payload", "4096", "--notify", "always"],
                 "B4": ["--max-payload", "64", "--notify", "poll"],
                 "B8": ["--max-payload", "64", "--notify", "always", "--latency", "--rate", "100000"]}
        pins = ["--cpu-producer", "2", "--cpu-consumer", "4"]
        for workload, values in extra.items():
            self.assertEqual(bench.arguments(workload, AFFINITY), [*common, *values, *pins])
            self.assertFalse({"--hook", "--chaos", "--crash-at", "--crash-at-syscall"} & set(values))

    def test_workers_get_two_physical_cores_and_the_harness_the_rest(self):
        smt = [(cpu, cpu//2) for cpu in range(16)]
        self.assertEqual(bench.choose_cpus(smt, set(range(16))),
                         {"producer": 2, "consumer": 4, "harness": [0, 1, *range(6, 16)]})
        # 只允許用一部分 CPU 時，從允許的裡面選。
        self.assertEqual(bench.choose_cpus(smt, {0, 4, 5, 8, 9}), {"producer": 4, "consumer": 8, "harness": [0]})
        for allowed in ({0, 1}, {0, 1, 2, 3}):
            with self.subTest(allowed=allowed), self.assertRaises(ValueError):
                bench.choose_cpus(smt, allowed)


class RunnerTests(unittest.TestCase):
    def run_bench(self, execute, output):
        with patch.object(bench, "prepare", return_value=copy.deepcopy(ENVIRONMENT)), \
                patch.object(bench, "host_snapshot", return_value={"load": [0, 0, 0], "busy_seconds": 1.0}), \
                patch.object(bench.os, "sched_setaffinity") as pin, patch.object(bench.time, "sleep"), \
                patch.object(bench.support, "execute_case", side_effect=execute) as calls, \
                contextlib.redirect_stdout(io.StringIO()) as stdout:
            code = bench.main(["--profile", "showcase", "--output-dir", str(output)])
        return code, calls, pin, stdout.getvalue()

    def test_every_planned_run_happens_once_in_order(self):
        seen = []
        def execute(binary, arguments, directory, timeout):
            planned = bench.plan()[len(seen)]
            seen.append(directory.name)
            data = record(planned)
            directory.mkdir(parents=True)
            (directory/"result.json").write_text(json.dumps(data))
            return data
        with tempfile.TemporaryDirectory() as temporary:
            output = Path(temporary)/"run"
            code, _, pin, stdout = self.run_bench(execute, output)
            manifest = json.loads((output/"manifest.json").read_text())
        self.assertEqual(seen, [run["directory"] for run in bench.plan()])
        self.assertEqual((code, manifest["complete"], len(manifest["runs"])), (0, True, 24))
        self.assertIn("RESULT status=PASS valid=24 invalid=0", stdout)
        pin.assert_called_once_with(0, set(AFFINITY["harness"]))

    def test_a_bad_run_is_kept_and_not_repeated(self):
        calls = []
        def execute(binary, arguments, directory, timeout):
            planned = bench.plan()[len(calls)]
            calls.append(directory.name)
            data = record(planned)
            if planned["index"] == 5:
                data["exit"] = 2
            directory.mkdir(parents=True)
            (directory/"result.json").write_text(json.dumps(data))
            return data
        with tempfile.TemporaryDirectory() as temporary:
            output = Path(temporary)/"run"
            code, _, _, stdout = self.run_bench(execute, output)
            kept = json.loads((output/bench.plan()[4]["directory"]/"result.json").read_text())
        self.assertEqual((code, len(calls), kept["exit"]), (1, 24, 2))
        self.assertIn("RESULT status=FAIL valid=23 invalid=1", stdout)

    def test_an_interrupted_batch_is_not_complete(self):
        def execute(binary, arguments, directory, timeout):
            raise KeyboardInterrupt
        with tempfile.TemporaryDirectory() as temporary:
            output = Path(temporary)/"run"
            with self.assertRaises(KeyboardInterrupt):
                self.run_bench(execute, output)
            self.assertIs(json.loads((output/"manifest.json").read_text())["complete"], False)

    def test_existing_results_are_never_overwritten(self):
        with tempfile.TemporaryDirectory() as temporary:
            (Path(temporary)/"old.json").write_text("{}")
            with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                self.run_bench(lambda *a, **k: self.fail("must not run"), Path(temporary))


class AnalysisTests(unittest.TestCase):
    def analyze(self, change=None, speeds=None, manifest_change=None):
        with tempfile.TemporaryDirectory() as temporary:
            source = Path(temporary)/"results"
            manifest = write_results(source, change, speeds)
            if manifest_change is not None:
                manifest_change(manifest)
                (source/"manifest.json").write_text(json.dumps(manifest))
            return analysis.analyze(source)

    def only(self, workload, engine, number):
        return lambda planned: (planned["workload"], planned["engine"], planned["round"]) == (workload, engine, number)

    def test_a_complete_set_passes_with_median_minimum_and_maximum(self):
        speeds = {("B1", "c", 1): 900_000, ("B1", "c", 2): 1_200_000, ("B1", "c", 3): 1_000_000}
        result = self.analyze(speeds=speeds)
        self.assertEqual((result["status"], result["valid"], result["problems"]), ("PASS", 24, []))
        group = result["groups"]["B1", "c"]
        self.assertEqual(group["messages_per_second"], {"median": 1_000_000, "min": 900_000, "max": 1_200_000})
        self.assertAlmostEqual(result["groups"]["B3", "c"]["mib_per_second"]["median"], 1_000_000*4096/2**20)

    def test_percentiles_are_the_upper_bound_of_their_bucket(self):
        group = self.analyze()["groups"]["B8", "cpp"]
        self.assertEqual(group["p50_ns"]["median"], 1024)
        self.assertEqual(group["p99_ns"]["median"], 1024)
        self.assertEqual(group["p99.9_ns"]["median"], 26624)
        self.assertEqual(analysis.percentile([[3, 1]], 50), 4)
        self.assertEqual(analysis.percentile([[3, 99], [5, 1]], 99), 4)
        self.assertEqual(analysis.percentile([[3, 99], [5, 1]], 99.9), 6)
        self.assertIsNone(analysis.percentile([], 50))

    def test_one_missing_sample_invalidates_its_group_only(self):
        chosen = self.only("B3", "cpp", 2)
        result = self.analyze(lambda planned, data: None if chosen(planned) else data)
        self.assertEqual((result["status"], result["valid"]), ("FAIL", 23))
        self.assertEqual(result["groups"]["B3", "cpp"]["status"], "INVALID")
        self.assertNotIn("messages_per_second", result["groups"]["B3", "cpp"])
        self.assertEqual(result["groups"]["B3", "c"]["status"], "VALID")

    def test_each_kind_of_bad_sample_is_named(self):
        def verify(data): data["workers"]["0"]["consumer"]["verify"]["gaps"] = 1
        def engine(data): data["workers"]["0"]["consumer"]["engine"] = "c"
        def controller(data): data["controller"]["engine"] = "c"
        def short(data): data["workers"]["0"]["consumer"]["measure"]["t_end_ns"] = 5*10**9
        def empty(data): data["workers"]["0"]["consumer"]["measure"]["count"] = 0
        def histogram(data): data["workers"]["0"]["consumer"]["latency_hist"] = []
        def parameters(data): data["command"][data["command"].index("--batch")+1] = "8"
        def extra(data): data["command"][2:2] = ["--chaos", "1"]
        def program(data): data["command"][0] = "/elsewhere/build/cpp/asan/ipc-cpp"
        def aborted(data): data["exit"] = 2
        def clock(data): data["workers"]["0"]["consumer"]["ts_negative"] = 3
        def shape(data): data["workers"] = {}
        for damage in (verify, engine, controller, short, empty, histogram, parameters, extra, program, aborted, clock, shape):
            chosen = self.only("B8", "cpp", 3)
            def change(planned, data):
                if chosen(planned):
                    damage(data)
                return data
            with self.subTest(damage=damage.__name__):
                result = self.analyze(change)
                sample = next(s for s in result["samples"] if chosen(s))
                self.assertEqual((result["status"], sample["status"], result["valid"]), ("FAIL", "INVALID", 23))
                self.assertTrue(sample["errors"])

    def test_a_copied_sample_does_not_count_twice(self):
        plan = bench.plan()
        twin = next(run for run in plan if (run["workload"], run["engine"], run["round"]) == ("B1", "c", 1))
        chosen = self.only("B1", "c", 2)
        result = self.analyze(lambda planned, data: record(twin) if chosen(planned) else data)
        sample = next(s for s in result["samples"] if chosen(s))
        self.assertEqual((result["status"], sample["status"]), ("FAIL", "INVALID"))
        self.assertIn("another run", "; ".join(sample["errors"]))

    def test_percentile_ranks_do_not_drift(self):
        thousand = [[8, 998], [9, 1], [10, 1]]
        self.assertEqual(analysis.percentile(thousand, 99.9), 10)  # 第 999 筆在 bucket 9，上界是 10
        self.assertEqual(analysis.percentile(thousand, 99), 9)

    def test_an_untraceable_or_unfinished_batch_fails_even_with_good_samples(self):
        def dirty(manifest): manifest["environment"]["modified_sources"] = ["c/src/queue.c"]
        def unknown(manifest): manifest["environment"]["commit"] = None
        def unfinished(manifest): manifest["complete"] = False
        def shorter(manifest): manifest["runs"].pop()
        def reordered(manifest): manifest["runs"].reverse()
        for change in (dirty, unknown, unfinished, shorter, reordered):
            with self.subTest(change=change.__name__):
                result = self.analyze(manifest_change=change)
                self.assertEqual(result["status"], "FAIL")
                self.assertTrue(result["problems"])


class NewestBatchTests(unittest.TestCase):
    def test_the_default_input_is_the_batch_measured_last_whatever_its_name(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            for name, run_id in (("showcase", "20260101T000000Z"), ("20260202T000000Z", "20260202T000000Z"),
                                 ("a-trial", "20260303T000000Z")):
                (root/name).mkdir()
                (root/name/"manifest.json").write_text(json.dumps({"run_id": run_id}))
            self.assertEqual(analysis.newest_batch(root).name, "a-trial")
            self.assertIsNone(analysis.newest_batch(root/"empty"))


class ReportTests(unittest.TestCase):
    def render(self, change=None):
        with tempfile.TemporaryDirectory() as temporary:
            source, target = Path(temporary)/"results", Path(temporary)/"report"
            write_results(source, change)
            with contextlib.redirect_stdout(io.StringIO()):
                code = analysis.main(["--input", str(source), "--output", str(target)])
            return code, {path.name: path.read_bytes() for path in target.iterdir()}

    def test_the_same_raw_results_give_the_same_bytes(self):
        first, second = self.render(), self.render()
        self.assertEqual(first, second)
        self.assertEqual((first[0], set(first[1])), (0, {"report.md", "samples.csv", "summary.csv"}))
        for name, content in first[1].items():
            self.assertNotIn(b"/elsewhere", content, name)

    def test_the_csv_keeps_all_24_samples_including_invalid_ones(self):
        def change(planned, data):
            if planned["index"] == 7:
                return None
            if planned["index"] == 9:
                data["exit"] = 2
            return data
        code, files = self.render(change)
        rows = list(csv.DictReader(io.StringIO(files["samples.csv"].decode())))
        self.assertEqual((code, len(rows)), (1, 24))
        self.assertEqual([row["index"] for row in rows if row["status"] == "INVALID"], ["7", "9"])
        self.assertTrue(all(row["errors"] for row in rows if row["status"] == "INVALID"))
        report = files["report.md"].decode()
        self.assertIn("INVALID", report)
        self.assertIn("22／24", report)

    def test_the_report_states_how_the_rate_was_kept(self):
        _, files = self.render()
        report = files["report.md"].decode()
        self.assertIn("C 有 50.0%、C++ 有 50.0%", report)  # 測試資料中，一半的訊息送出時已落後時程
        self.assertIn("含熱身", report)
        chosen = lambda planned: (planned["workload"], planned["engine"]) == ("B8", "cpp")
        _, files = self.render(lambda planned, data: None if chosen(planned) else data)
        report_with_one = files["report.md"].decode()
        self.assertIn("C 有 50.0%", report_with_one)
        self.assertNotIn("C++ 有", report_with_one)
        for phrase in ("WSL2", "不比較語言", "可能出現負值", "CPU 頻率"):
            self.assertIn(phrase, report)

    def test_only_number_columns_are_aligned_to_the_right(self):
        _, files = self.render()
        report = files["report.md"].decode()
        self.assertIn("| 項目 | 內容 |\n|---|---|\n", report)
        self.assertIn("| workload | 內容 | 百萬筆／秒：中位數（最小–最大） | MiB／秒：中位數（最小–最大） |\n|---|---|---:|---:|\n", report)


if __name__ == "__main__":
    unittest.main()
