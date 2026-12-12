#!/usr/bin/env python3
"""依 PLAN §14 的固定計畫量測 24 次；不挑樣本、不重跑，原始結果全部保留。"""

import argparse
from datetime import datetime, timezone
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import subprocess
import sys
import time

sys.path.insert(0, str(Path(__file__).resolve().parent))
import ipc_test_support as support  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
ENGINES = ("c", "cpp")
ROUNDS = 3
MEASURE_SECONDS = 5
COMMON = ["--capacity", "1024", "--profile", "perf", "--api", "copy", "--batch", "1", "--spin", "0",
          "--warmup-s", "1", "--duration-s", str(MEASURE_SECONDS)]
WORKLOADS = {
    "B1": ["--max-payload", "64", "--notify", "always"],
    "B3": ["--max-payload", "4096", "--notify", "always"],
    "B4": ["--max-payload", "64", "--notify", "poll"],
    "B8": ["--max-payload", "64", "--notify", "always", "--latency", "--rate", "100000"],
}
SOURCES = ("c", "cpp", "scripts")


def plan():
    """每輪四種 workload 各跑兩個 engine；下一輪交換先後，避免同一個 engine 總是先跑。"""
    runs = []
    for number in range(1, ROUNDS+1):
        for workload in WORKLOADS:
            for engine in ENGINES if number % 2 else ENGINES[::-1]:
                index = len(runs)+1
                runs.append({"index": index, "round": number, "workload": workload, "engine": engine,
                             "directory": f"{index:02d}-{workload}-{engine}-r{number}"})
    return runs


def arguments(workload, affinity):
    return [*COMMON, *WORKLOADS[workload], "--cpu-producer", str(affinity["producer"]),
            "--cpu-consumer", str(affinity["consumer"])]


def choose_cpus(topology, allowed):
    """兩個 worker 各用一個實體核心；第一個核心與其餘的留給 harness 和 Controller。"""
    cores = {}
    for cpu, core in sorted(topology):
        if cpu in allowed:
            cores.setdefault(core, []).append(cpu)
    if len(cores) < 3:
        raise ValueError("The measurement needs three physical cores")
    first, producer, consumer, *others = cores.values()
    return {"producer": producer[0], "consumer": consumer[0],
            "harness": sorted(cpu for group in (first, *others) for cpu in group)}


def read_topology():
    text = subprocess.run(["lscpu", "-p=CPU,CORE"], check=True, capture_output=True, text=True).stdout
    return [tuple(int(value) for value in line.split(",")) for line in text.splitlines() if not line.startswith("#")]


def git(*words):
    return subprocess.run(["git", *words], cwd=ROOT, check=True, capture_output=True, text=True).stdout.strip()


def engine_facts(engine):
    """編譯器與 flags 取自實際使用的 build.ninja，不抄設定檔。"""
    build = ROOT/f"build/{engine}/release"
    cache = (build/"CMakeCache.txt").read_text(encoding="utf-8")
    name = "CMAKE_C_COMPILER" if engine == "c" else "CMAKE_CXX_COMPILER"
    compiler = re.search(rf"^{name}:\w+=(.+)$", cache, re.MULTILINE).group(1)
    version = subprocess.run([compiler, "--version"], check=True, capture_output=True, text=True).stdout
    ninja = (build/"build.ninja").read_text(encoding="utf-8")
    flags = sorted({line.split("=", 1)[1].strip() for line in ninja.splitlines()
                    if re.match(r"  FLAGS = .*-std=", line)})
    binary = build/f"ipc-{engine}"
    return {"compiler": version.splitlines()[0], "flags": flags,
            "sha256": hashlib.sha256(binary.read_bytes()).hexdigest()}


def prepare():
    """先建置，執行檔才確定對應目前的原始碼；再記下足以追溯這批數字的環境。"""
    for engine in ENGINES:
        subprocess.run([sys.executable, "-B", str(ROOT/"scripts/build_all.py"), "--engine", engine,
                        "--preset", "release"], cwd=ROOT, check=True, stdout=subprocess.DEVNULL)
    topology = read_topology()
    allowed = os.sched_getaffinity(0)
    cpu = re.search(r"^model name\s*:\s*(.+)$", Path("/proc/cpuinfo").read_text(), re.MULTILINE)
    changed = git("status", "--porcelain", "--", *SOURCES).splitlines()
    return {"commit": git("rev-parse", "HEAD"), "modified_sources": [line[3:] for line in changed],
            "kernel": platform.release(), "wsl": "microsoft" in platform.release().lower(),
            "cpu_model": cpu.group(1) if cpu else None, "logical_cpus": len(topology),
            "physical_cores": len({core for _, core in topology}),
            "memory_total_bytes": os.sysconf("SC_PAGE_SIZE")*os.sysconf("SC_PHYS_PAGES"),
            "affinity": choose_cpus(topology, allowed),
            "engines": {engine: engine_facts(engine) for engine in ENGINES}}


def host_snapshot():
    """全機的忙碌 CPU 秒數；扣掉兩個 worker 之後，可看出量測期間有沒有別的工作在跑。"""
    fields = [int(value) for value in Path("/proc/stat").read_text().splitlines()[0].split()[1:9]]
    busy = sum(fields)-fields[3]-fields[4]
    return {"load": list(os.getloadavg()), "busy_seconds": busy/os.sysconf("SC_CLK_TCK")}


def worker_cpu_seconds(record):
    try:
        session = record["controller"]["sessions"][0]
        return sum(session[role][key] for role in ("producer", "consumer") for key in ("utime_us", "stime_us"))/1e6
    except (KeyError, TypeError, IndexError):
        return None


def write_json(path, value):
    temporary = path.with_suffix(".tmp")
    temporary.write_text(json.dumps(value, indent=2)+"\n", encoding="utf-8")
    os.replace(temporary, path)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--profile", choices=("showcase",), default="showcase")
    parser.add_argument("--output-dir", type=Path, help="New directory; default bench/results/<time>")
    parser.add_argument("--list", action="store_true", help="Print the plan without running anything")
    args = parser.parse_args(argv)
    if args.list:
        print(json.dumps({"status": "LISTED", "runs": plan(), "common_arguments": COMMON, "workloads": WORKLOADS}, indent=2))
        return 0
    if sys.platform != "linux":
        parser.error("Run the measurement in Linux/WSL")
    run_id = datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%SZ")
    output = (args.output_dir or ROOT/f"bench/results/{run_id}").resolve()
    if output.exists() and any(output.iterdir()):
        parser.error("Output directory must be new or empty; earlier samples are never replaced")
    environment = prepare()
    output.mkdir(parents=True, exist_ok=True)
    manifest = {"schema_version": 1, "profile": args.profile, "run_id": run_id, "complete": False,
                "environment": environment, "runs": plan()}
    write_json(output/"manifest.json", manifest)
    # 子程序會繼承這個遮罩；worker 再由 engine 自己綁到指定的 CPU。
    os.sched_setaffinity(0, set(environment["affinity"]["harness"]))
    for run in manifest["runs"]:
        print(f"RUN {run['index']:02d}/{len(manifest['runs'])} round={run['round']} "
              f"workload={run['workload']} engine={run['engine']}", flush=True)
        time.sleep(1)
        before = host_snapshot()
        record = support.execute_case(ROOT/f"build/{run['engine']}/release/ipc-{run['engine']}",
                                      arguments(run["workload"], environment["affinity"]),
                                      output/run["directory"], timeout=30)
        after = host_snapshot()
        used = worker_cpu_seconds(record)
        run["host"] = {"load_before": before["load"], "load_after": after["load"],
                       "other_cpu_seconds": None if used is None else
                       round(after["busy_seconds"]-before["busy_seconds"]-used, 3)}
        write_json(output/"manifest.json", manifest)
    manifest["complete"] = True
    write_json(output/"manifest.json", manifest)
    import analyze_results
    result = analyze_results.analyze(output)
    for sample in result["samples"]:
        if sample["status"] != "VALID":
            print(f"INVALID {sample['directory']}: {'; '.join(sample['errors'])}", file=sys.stderr)
    for problem in result["problems"]:
        print(f"PROBLEM {problem}", file=sys.stderr)
    print(f"RESULT status={result['status']} valid={result['valid']} "
          f"invalid={len(result['samples'])-result['valid']} results={output}")
    return 0 if result["status"] == "PASS" else 1


if __name__ == "__main__":
    raise SystemExit(main())
