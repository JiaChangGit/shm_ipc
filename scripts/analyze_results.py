#!/usr/bin/env python3
"""由原始結果重新判定每個樣本並產生報告；同一份輸入一定得到相同的位元組。"""

import argparse
import csv
import json
from pathlib import Path
import re
import statistics
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
import bench_all as bench  # noqa: E402
import ipc_test_support as support  # noqa: E402
from ipc_pattern import HISTOGRAM_BUCKETS, histogram_low  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
PERCENTILES = (50, 95, 99, 99.9)
PLANNED = ("index", "round", "workload", "engine", "directory")
NAMES = {"c": "C", "cpp": "C++"}
# 與 T012 相同的容差：區間的兩端由 Consumer 收到訊息的時刻決定，不會剛好是整秒。
SHORTEST, LONGEST = bench.MEASURE_SECONDS-0.1, bench.MEASURE_SECONDS+0.3


def percentile(histogram, percent):
    """回報該名次所在 bucket 的上界；bucket 的相對寬度最多 12.5%，不內插。"""
    total = sum(count for _, count in histogram)
    if not total:
        return None
    rank = -(-round(percent*10)*total//1000)
    seen = 0
    for index, count in sorted(histogram):
        seen += count
        if seen >= rank:
            return histogram_low(index+1) if index+1 < HISTOGRAM_BUCKETS else 2**64
    raise ValueError("Histogram rank is out of range")


def sample_errors(planned, record, affinity):
    """一筆樣本要執行成功、參數相同、engine 相同、區間完整，缺一項就不能用。"""
    workload, engine = planned["workload"], planned["engine"]
    errors = list(support.validate_clean(record))
    command = record["command"]
    if Path(command[0]).parts[-4:] != ("build", engine, "release", f"ipc-{engine}"):
        errors.append("a different program was measured")
    if command[1:-2] != ["run", *bench.arguments(workload, affinity)] or command[-2] != "--out-dir":
        errors.append("the arguments differ from the plan")
    if Path(command[-1]).name != planned["directory"]:
        errors.append(f"the result belongs to another run: {Path(command[-1]).name}")
    workers = record["workers"]["0"]
    if {record["controller"]["engine"], *(workers[role]["engine"] for role in ("producer", "consumer"))} != {engine}:
        errors.append("the statistics name another engine")
    consumer = workers["consumer"]
    measure = consumer["measure"]
    seconds = (measure["t_end_ns"]-measure["t_start_ns"])/1e9
    if not SHORTEST <= seconds <= LONGEST:
        errors.append(f"the measured interval is {seconds:.3f} s")
    if measure["count"] <= 0:
        errors.append("no message was measured")
    if workload == "B8":
        if sum(count for _, count in consumer["latency_hist"]) != measure["count"]:
            errors.append("the latency histogram does not cover every measured message")
        if consumer["ts_negative"]:
            errors.append(f"{consumer['ts_negative']} latencies were negative")
    return errors


def sample_metrics(planned, record):
    producer, consumer = (record["workers"]["0"][role] for role in ("producer", "consumer"))
    measure = consumer["measure"]
    seconds = (measure["t_end_ns"]-measure["t_start_ns"])/1e9
    metrics = {"seconds": seconds, "messages": measure["count"],
               "messages_per_second": measure["count"]/seconds,
               "mib_per_second": measure["bytes"]/seconds/2**20,
               "wakes_per_message": producer["futex_wakes"]/producer["count"],
               "producer_waits_per_million": producer["futex_waits"]/producer["count"]*1e6,
               "consumer_waits_per_million": consumer["futex_waits"]/consumer["count"]*1e6,
               "cpu_seconds_per_million": bench.worker_cpu_seconds(record)/(consumer["count"]/1e6)}
    if planned["workload"] == "B8":
        metrics.update({f"p{percent:g}_ns": percentile(consumer["latency_hist"], percent) for percent in PERCENTILES})
        metrics["late_share"] = producer["rate_lag"]/producer["count"]
    return metrics


def manifest_problems(manifest):
    problems = []
    if manifest.get("schema_version") != 1 or manifest.get("profile") != "showcase":
        problems.append("unknown manifest")
    if manifest.get("complete") is not True:
        problems.append("the batch did not finish")
    if [{key: run.get(key) for key in PLANNED} for run in manifest["runs"]] != bench.plan():
        problems.append("the recorded runs are not the planned 24 in order")
    environment = manifest["environment"]
    if not re.fullmatch(r"[0-9a-f]{40}", environment.get("commit") or ""):
        problems.append("the commit is unknown")
    if environment.get("modified_sources") != []:
        problems.append(f"sources differ from the commit: {environment.get('modified_sources')}")
    return problems


def analyze(directory):
    directory = Path(directory)
    manifest = json.loads((directory/"manifest.json").read_text(encoding="utf-8"))
    environment = manifest["environment"]
    hosts = {run.get("directory"): run.get("host") or {} for run in manifest["runs"]}
    samples = []
    for planned in bench.plan():
        sample = {**planned, "errors": [], "metrics": {}, "host": hosts.get(planned["directory"], {})}
        try:
            record = json.loads((directory/planned["directory"]/"result.json").read_text(encoding="utf-8"))
            sample["errors"] = sample_errors(planned, record, environment["affinity"])
            if not sample["errors"]:
                sample["metrics"] = sample_metrics(planned, record)
        except (OSError, ValueError) as error:
            sample["errors"] = [f"no readable result: {type(error).__name__}"]
        except (KeyError, TypeError, IndexError, ZeroDivisionError) as error:
            sample["errors"].append(f"incomplete result: {type(error).__name__} {error}")
        sample["status"] = "INVALID" if sample["errors"] else "VALID"
        samples.append(sample)
    groups = {}
    for workload in bench.WORKLOADS:
        for engine in bench.ENGINES:
            members = [s for s in samples if (s["workload"], s["engine"]) == (workload, engine)]
            group = {"status": "VALID" if all(s["status"] == "VALID" for s in members) else "INVALID"}
            if group["status"] == "VALID":
                for name in members[0]["metrics"]:
                    values = [s["metrics"][name] for s in members]
                    group[name] = {"median": statistics.median(values), "min": min(values), "max": max(values)}
            groups[workload, engine] = group
    problems = manifest_problems(manifest)
    valid = sum(sample["status"] == "VALID" for sample in samples)
    return {"status": "PASS" if valid == len(samples) and not problems else "FAIL", "valid": valid,
            "problems": problems, "samples": samples, "groups": groups, "manifest": manifest}


def newest_batch(root):
    """依量測開始的時間找最新的一批；資料夾可以自訂名稱，不能靠名稱排序。"""
    batches = [(json.loads(path.read_text(encoding="utf-8"))["run_id"], path.parent)
               for path in Path(root).glob("*/manifest.json")]
    return max(batches)[1] if batches else None


def table(header, rows, text_columns=1):
    return ["| "+" | ".join(header)+" |",
            "|"+"|".join("---" if i < text_columns else "---:" for i in range(len(header)))+"|",
            *("| "+" | ".join(row)+" |" for row in rows)]


def cell(group, name, pattern, scale=1.0):
    """中位數（最小–最大）；組內有任何無效樣本時不給數字。"""
    if group["status"] != "VALID":
        return "INVALID"
    low, middle, high = (pattern.format(group[name][key]*scale) for key in ("min", "median", "max"))
    return f"{middle}（{low}–{high}）"


def render(result):
    environment, groups = result["manifest"]["environment"], result["groups"]
    affinity = environment["affinity"]
    pairs = [(workload, engine) for workload in bench.WORKLOADS for engine in bench.ENGINES]
    throughput = [pair for pair in pairs if pair[0] != "B8"]
    latency = [pair for pair in pairs if pair[0] == "B8"]
    label = lambda pair: f"{pair[0]} {NAMES[pair[1]]}"
    late = [f"{NAMES[pair[1]]} 有 {groups[pair]['late_share']['median']*100:.1f}%"
            for pair in latency if groups[pair]["status"] == "VALID"]
    lines = [
        "# C／C++ 的效能觀察值", "",
        f"狀態：{result['status']}，有效樣本 {result['valid']}／{len(result['samples'])}。"
        f"批次 `{result['manifest']['run_id']}`，來源 commit `{(environment['commit'] or 'unknown')[:12]}`。", "",
        "本檔由 `scripts/analyze_results.py` 從原始結果產生，不要手動修改。同一份原始結果重新產生時，內容逐位元組相同。", ""]
    if result["problems"]:
        lines += ["這一批不能當作 Gate 的證據："+"；".join(result["problems"])+"。", ""]
    lines += [
        "## 怎麼讀這些數字", "",
        "- 這是一台 WSL2 虛擬機上的觀察值，只描述這台機器、這組編譯器與這個 commit，不是硬體效能的承諾。",
        "- 每組只有 3 個樣本。表中是中位數與全距，不做顯著性檢定，也不比較語言的快慢。",
        "- 所有樣本都保留，失敗的也列在最後；沒有補跑，也沒有剔除離群值。", "",
        "## 環境", "",
        *table(["項目", "內容"], [
            ["CPU", f"{environment['cpu_model']}，{environment['physical_cores']} 核心、{environment['logical_cpus']} 邏輯 CPU"],
            ["記憶體", f"{environment['memory_total_bytes']/2**30:.1f} GiB"],
            ["核心版本", f"{environment['kernel']}{'（WSL2）' if environment['wsl'] else ''}"],
            ["綁定的 CPU", f"Producer {affinity['producer']}、Consumer {affinity['consumer']}，分屬不同實體核心；harness 與 Controller 使用其他核心"],
            *([f"{NAMES[engine]} 編譯", f"{facts['compiler']}；`{'`、`'.join(facts['flags'])}`"]
              for engine, facts in environment["engines"].items())], text_columns=2), "",
        f"共同參數：`{' '.join(bench.COMMON)}`。熱身 1 秒後量測 {bench.MEASURE_SECONDS} 秒；每輪交換兩個 engine 的先後。", "",
        "## 吞吐量", "",
        *table(["workload", "內容", "百萬筆／秒：中位數（最小–最大）", "MiB／秒：中位數（最小–最大）"], [
            [label(pair), {"B1": "64 B、always", "B3": "4096 B、always", "B4": "64 B、poll"}[pair[0]],
             cell(groups[pair], "messages_per_second", "{:.3f}", 1e-6), cell(groups[pair], "mib_per_second", "{:,.0f}")]
            for pair in throughput], text_columns=2), "",
        "MiB 只算 payload。perf profile 的 Producer 重複使用同一份 payload，Consumer 只檢查序號與長度，所以 B3 的頻寬"
        "不含產生與逐位元組驗證資料的時間。", "",
        "## 延遲（B8，64 B、always、每秒 100,000 筆）", "",
        *table(["engine", *(f"P{percent:g} µs" for percent in PERCENTILES), "實際百萬筆／秒"], [
            [NAMES[pair[1]], *(cell(groups[pair], f"p{percent:g}_ns", "{:.2f}", 1e-3) for percent in PERCENTILES),
             cell(groups[pair], "messages_per_second", "{:.4f}", 1e-6)] for pair in latency]), "",
        "數值是所在 histogram bucket 的上界，bucket 寬度最多是數值的 12.5%；比這個小的差別看不出來。"
        "延遲從 Producer 寫入 slot 之前，算到 Consumer 看見訊息、複製之前。", ""]
    if late:
        lines += [
            f"**每秒 100,000 筆只是平均值。** 取三次的中位數，{'、'.join(late)} "
            "的訊息在送出時已經落後時程。Producer 睡過頭之後不再睡，直接把欠的訊息連續送出，所以訊息是一小批一小批到的，"
            "延遲包含在批次裡排隊的時間。這不是「每 10 微秒一筆」的延遲。", ""]
    lines += [
        "## 解讀用的計數", "",
        *table(["workload", "每筆的 futex wake 次數", "Producer 每百萬筆的等待", "Consumer 每百萬筆的等待", "每百萬筆的 CPU 秒數"], [
            [label(pair), cell(groups[pair], "wakes_per_message", "{:.3f}"),
             cell(groups[pair], "producer_waits_per_million", "{:,.1f}"),
             cell(groups[pair], "consumer_waits_per_million", "{:,.1f}"),
             cell(groups[pair], "cpu_seconds_per_million", "{:.3f}")] for pair in pairs]), "",
        "這張表的次數與 CPU 秒數都取自整個 session，含熱身；吞吐量與延遲只算量測的 5 秒。"
        "always 模式每發布一次就呼叫一次 futex wake，不管對方有沒有在睡。B1 與 B4 只差在通知方式。", "",
        "## 全部樣本", "",
        *table(["#", "輪", "workload", "engine", "狀態", "百萬筆／秒", "P50 µs", "P99 µs", "其他程式的 CPU 秒數", "開始前負載"], [
            [str(s["index"]), str(s["round"]), s["workload"], NAMES[s["engine"]], s["status"],
             f"{s['metrics']['messages_per_second']/1e6:.4f}" if s["metrics"] else "—",
             *(f"{s['metrics'][key]/1e3:.2f}" if key in s["metrics"] else "—" for key in ("p50_ns", "p99_ns")),
             "—" if s["host"].get("other_cpu_seconds") is None else f"{s['host']['other_cpu_seconds']:.2f}",
             f"{s['host']['load_before'][0]:.2f}" if s["host"].get("load_before") else "—"] for s in result["samples"]],
               text_columns=5), "",
        "「其他程式的 CPU 秒數」是整台虛擬機忙碌的時間扣掉兩個 worker，每次執行約 6 秒。"
        "虛擬機的忙碌時間由時脈中斷取樣，B8 這種不斷短暫睡醒的程式會被少算，所以可能出現負值；只能用來發現明顯的干擾。"
        "Windows 主機上的其他工作、CPU 頻率與散熱狀態，從 WSL2 裡都看不到。", ""]
    broken = [s for s in result["samples"] if s["errors"]]
    if broken:
        lines += ["無效的原因：", "", *(f"- `{s['directory']}`：{'；'.join(s['errors'])}" for s in broken), ""]
    return "\n".join(lines)


def write_csv(path, rows):
    names = list(dict.fromkeys(name for row in rows for name in row))
    with path.open("w", newline="", encoding="utf-8") as stream:
        writer = csv.DictWriter(stream, names, restval="", lineterminator="\n")
        writer.writeheader()
        writer.writerows(rows)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--input", type=Path, help="One batch directory; default: the newest in bench/results")
    parser.add_argument("--output", type=Path, default=ROOT/"bench/report")
    args = parser.parse_args(argv)
    source = args.input
    if source is None:
        source = newest_batch(ROOT/"bench/results")
        if source is None:
            parser.error("No batch in bench/results; run scripts/bench_all.py first")
    try:
        result = analyze(source)
    except (OSError, ValueError, KeyError, TypeError) as error:
        parser.error(f"Cannot read {source}: {error}")
    args.output.mkdir(parents=True, exist_ok=True)
    (args.output/"report.md").write_text(render(result), encoding="utf-8")
    write_csv(args.output/"samples.csv", [
        {**{key: s[key] for key in ("index", "round", "workload", "engine", "status")},
         "errors": "; ".join(s["errors"]), **s["metrics"],
         "other_cpu_seconds": s["host"].get("other_cpu_seconds", "")} for s in result["samples"]])
    write_csv(args.output/"summary.csv", [
        {"workload": workload, "engine": engine, "status": group["status"],
         **{f"{name}_{key}": value[key] for name, value in group.items() if isinstance(value, dict)
            for key in ("median", "min", "max")}} for (workload, engine), group in result["groups"].items()])
    print(f"RESULT status={result['status']} valid={result['valid']} "
          f"invalid={len(result['samples'])-result['valid']} report={args.output/'report.md'}")
    return 0 if result["status"] == "PASS" else 1


if __name__ == "__main__":
    raise SystemExit(main())
