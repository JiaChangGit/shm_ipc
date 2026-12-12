#!/usr/bin/env python3
"""依固定案例執行程序測試；判定以輸出檔、退出碼與資源回收共同決定。"""

import argparse
import ast
from concurrent.futures import ThreadPoolExecutor
from datetime import datetime, timezone
import fnmatch
import hashlib
import importlib
import json
import math
import os
from pathlib import Path
import signal
import shutil
import subprocess
import sys
import threading
import time

ROOT = Path(__file__).resolve().parents[1]
CATALOG = ROOT / "tests/scenarios.json"
INTEROP_ENGINES = ("c", "cpp")
SUITES = {"smoke", "scenario", "crash", "stress", "sweep", "large", "soak", "interop"}
CHECKS_BY_EXPECTED = {
    "clean": {"producer_waited", "consumer_waited", "no_futex", "epoch_mismatch",
              "no_late_ready", "under_2_seconds", "under_120_seconds", "timeout_preserved",
              "measure_2_seconds", "batched_flushes", "100_sessions", "fds_equal",
              "signal_storm_delivered", "soak_resources", "interop_engines",
              "woken_by_peer"},
    "aborted": {"under_5_seconds", "injected_worker_killed", "three_fresh_sessions",
                "sigint_delivered", "interop_engines", "woken_by_peer"},
    "controller_crash": {"controller_sigkill"},
    "parallel_clean": {"parallel_overlap"},
    "sweep": set(),
}


def validate_checks(case):
    expected = case.get("expected")
    checks = case.get("checks", [])
    if expected not in CHECKS_BY_EXPECTED or not isinstance(checks, list) or any(
            not isinstance(check, str) for check in checks):
        raise ValueError(f"Invalid checks: {case.get('id')}")
    unsupported = set(checks) - CHECKS_BY_EXPECTED[expected]
    if unsupported:
        raise ValueError(f"Unsupported checks for {expected}: {sorted(unsupported)}")


def support_module():
    return importlib.import_module("ipc_test_support")


def load_catalog(path=CATALOG):
    document = json.loads(Path(path).read_text(encoding="utf-8"))
    if not isinstance(document, dict):
        raise ValueError("Scenario catalog must be an object")
    cases = document.get("cases")
    if document.get("schema_version") != 1 or not isinstance(cases, list):
        raise ValueError("Unsupported scenario catalog")
    identifiers = set()
    for case in cases:
        if not isinstance(case, dict):
            raise ValueError("Scenario must be an object")
        identifier = case.get("id")
        if not isinstance(identifier, str) or not identifier or identifier in identifiers:
            raise ValueError(f"Invalid or duplicate scenario ID: {identifier}")
        identifiers.add(identifier)
        if case.get("expected") not in {"clean", "parallel_clean", "aborted", "controller_crash", "sweep"}:
            raise ValueError(f"Invalid expected outcome: {identifier}")
        if (not isinstance(case.get("arguments"), list)
            or any(not isinstance(value, str) for value in case["arguments"])
            or type(case.get("timeout_seconds")) not in (int, float)
            or not math.isfinite(case["timeout_seconds"]) or case["timeout_seconds"] <= 0):
            raise ValueError(f"Invalid command or timeout: {identifier}")
        if not isinstance(case.get("suites"), list) or not case["suites"] or not set(case["suites"]) <= SUITES:
            raise ValueError(f"Unknown suite: {identifier}")
        validate_checks(case)
        if case["expected"] == "parallel_clean" and (
                not isinstance(case.get("parallel_arguments"), list)
                or len(case["parallel_arguments"]) != 2
                or any(not isinstance(values, list) or any(not isinstance(v, str) for v in values)
                       for values in case["parallel_arguments"])):
            raise ValueError(f"Parallel case must contain exactly two commands: {identifier}")
    validate_interop(document)
    return document


def validate_interop(document):
    """互通矩陣只引用既有案例；寫錯或重複時拒絕，不能讓矩陣默默變小。"""
    if "interop" not in document:
        return
    matrix = document["interop"]
    pairs = matrix.get("pairs") if isinstance(matrix, dict) else None
    names = matrix.get("cases") if isinstance(matrix, dict) else None
    if (not isinstance(pairs, list) or not pairs or any(
            not isinstance(pair, list) or len(pair) != 2 or any(engine not in INTEROP_ENGINES for engine in pair)
            for pair in pairs) or len({tuple(pair) for pair in pairs}) != len(pairs)):
        raise ValueError("Interop pairs must be distinct [producer, consumer] engines")
    cases = {case["id"]: case for case in document["cases"]}
    if not isinstance(names, list) or not names or len(set(names)) != len(names):
        raise ValueError("Interop cases must be distinct scenario IDs")
    for name in names:
        if name not in cases or cases[name]["expected"] not in {"clean", "aborted"} or cases[name].get("event"):
            raise ValueError(f"Interop needs an existing single-run case: {name}")


def interop_cases(document):
    """由既有案例展開，參數、期限與判定逐字沿用；另加兩端的 engine 與喚醒方式兩項檢查（D010）。"""
    matrix = document.get("interop")
    if matrix is None:
        return []
    bases = {case["id"]: case for case in document["cases"]}
    return [{**bases[name], "id": f"{matrix['scenario']}-{producer}-{consumer}-{name}",
             "scenario": matrix["scenario"], "suites": ["interop"], "base_case": name,
             "checks": [*bases[name].get("checks", []), "interop_engines", "woken_by_peer"],
             "producer_engine": producer, "consumer_engine": consumer}
            for producer, consumer in matrix["pairs"] for name in matrix["cases"]]


def select_cases(document, suites, patterns=()):
    selected = [case for case in document["cases"] if set(case["suites"]) & set(suites)]
    if "interop" in suites:
        selected += interop_cases(document)
    if patterns:
        selected = [case for case in selected if any(
            fnmatch.fnmatchcase(case["id"], pattern) or fnmatch.fnmatchcase(case["scenario"], pattern)
            for pattern in patterns)]
    return selected


def binary_path(engine, preset):
    if engine == "rust":
        return ROOT / "rust/target/release/ipc-rust"
    return ROOT / f"build/{engine}/{preset}/ipc-{'cpp' if engine == 'cpp' else 'c'}"


def available_memory():
    evidence = {}
    try:
        for line in Path("/proc/meminfo").read_text().splitlines():
            if line.startswith("MemAvailable:"):
                evidence["mem_available_bytes"] = int(line.split()[1]) * 1024
                break
    except (OSError, ValueError):
        pass
    try:
        maximum = Path("/sys/fs/cgroup/memory.max").read_text().strip()
        if maximum != "max":
            current = int(Path("/sys/fs/cgroup/memory.current").read_text().strip())
            evidence["cgroup_available_bytes"] = max(0, int(maximum)-current)
    except (OSError, ValueError):
        pass
    limits = list(evidence.values())
    evidence["effective_available_bytes"] = min(limits) if limits else None
    return evidence


def large_memory_check(case):
    if case.get("resource_check") != "large_memory":
        return None
    evidence = available_memory()
    image_bytes = 4096 + 65536 * 4160
    required = image_bytes + 256*1024*1024
    evidence.update(image_bytes=image_bytes, reserve_bytes=256*1024*1024,
                    required_available_bytes=required)
    available = evidence["effective_available_bytes"]
    if available is not None and available < required:
        return {"status": "SKIPPED", "reason": "Insufficient available memory for the large mapping and reserve",
                "resource_evidence": evidence}
    return None


def _worker(record, role, session="0"):
    return record.get("workers", {}).get(str(session), {}).get(role, {})


def interop_errors(case, record, preset):
    """兩端都要是指定的 engine。否則同語言的兩個 worker 也會通過其他所有檢查。

    統計檔的 engine 由各語言的 worker 自己寫；Controller 另記實際啟動的路徑。被 SIGKILL 的
    worker 來不及寫統計檔，只有這個角色可以只靠路徑判斷。
    """
    wanted = {role: case.get(f"{role}_engine") for role in ("producer", "consumer")}
    if preset is None or any(engine not in INTEROP_ENGINES for engine in wanted.values()):
        return ["Interop case does not name both engines"]
    controller = record.get("controller")
    sessions = controller.get("sessions") if isinstance(controller, dict) else None
    if not isinstance(sessions, list) or len(sessions) != 1 or not isinstance(sessions[0], dict):
        return ["Interop run has no single controller session"]
    errors = []
    if controller.get("engine") != wanted["producer"]:
        errors.append(f"controller engine {controller.get('engine')} is not {wanted['producer']}")
    for role, engine in wanted.items():
        process = sessions[0].get(role)
        path = process.get("exe") if isinstance(process, dict) else None
        if path != str(binary_path(engine, preset)):
            errors.append(f"{role} ran {path}, expected the {engine} binary")
        if case["expected"] == "aborted" and role == case.get("crash_role"):
            continue
        if _worker(record, role).get("engine") != engine:
            errors.append(f"{role} statistics name engine {_worker(record, role).get('engine')}, expected {engine}")
    return errors


def wake_errors(case, record):
    """等待應由對方喚醒，不是靠切片逾時（D010）。

    兩個 engine 對 epoch 或 waiters 的位置看法不同時，通知會送錯地方；50 ms 的切片仍讓
    傳輸完成，其他判定都看不出來。一次逾時可能只是系統停頓（D009），超過一半才算失敗。
    """
    errors = []
    for role in ("producer", "consumer"):
        if case["expected"] == "aborted" and role == case.get("crash_role"):
            continue
        waits, timeouts = (_worker(record, role).get(key) for key in ("futex_waits", "slice_timeouts"))
        if type(waits) is not int or type(timeouts) is not int:
            errors.append(f"{role}: wait counters are missing")
        elif timeouts > 1 and 2 * timeouts > waits:
            errors.append(f"{role}: {timeouts} of {waits} waits ended by the slice, not by the peer")
    return errors


def validate_soak(record):
    errors = []
    for role in ("producer", "consumer"):
        samples = record.get("samples", {}).get(role, [])
        if len(samples) < 20:
            errors.append(f"{role}: fewer than 20 resource samples")
            continue
        if any(not isinstance(s, dict) or type(s.get("fd_count")) is not int
               or type(s.get("pss_kb")) is not int or s["fd_count"] < 0 or s["pss_kb"] < 0
               for s in samples):
            errors.append(f"{role}: incomplete resource sample")
            continue
        if len({sample["fd_count"] for sample in samples}) != 1:
            errors.append(f"{role}: fd count changed during soak")
        latter = [sample["pss_kb"] for sample in samples[len(samples)//2:]]
        if latter[-1] > latter[0] and all(b >= a for a, b in zip(latter, latter[1:])):
            errors.append(f"{role}: PSS continuously grew in the latter half")
    return errors


def check_expectations(case, record):
    """額外條件逐項列出，避免程序成功退出就被當成所有保證成立。"""
    validate_checks(case)
    support = support_module()
    expected = case["expected"]
    if expected == "clean":
        errors = list(support.validate_clean(record, expected_count=case.get("messages")))
    elif expected == "aborted":
        errors = list(support.validate_aborted(record, reason=case.get("reason", 1),
                                               fresh_counts=case.get("fresh_counts")))
    elif expected == "controller_crash":
        errors = list(support.validate_controller_crash(record))
    else:
        raise ValueError(f"Unexpected checker: {expected}")
    producer = _worker(record, "producer")
    consumer = _worker(record, "consumer")
    for check in case.get("checks", ()):
        if check == "producer_waited" and producer.get("futex_waits", 0) <= 0:
            errors.append("producer did not call futex_wait")
        elif check == "consumer_waited" and consumer.get("futex_waits", 0) <= 0:
            errors.append("consumer did not call futex_wait")
        elif check == "no_futex":
            if any(_worker(record, role).get(key) != 0 for role in ("producer", "consumer")
                   for key in ("futex_waits", "futex_wakes")):
                errors.append("POLL worker used a queue futex")
        elif check == "epoch_mismatch" and consumer.get("futex_eagain", 0) < 1:
            errors.append("consumer did not observe the changed epoch")
        elif check == "no_late_ready":
            if any(_worker(record, role).get("late_ready") != 0 for role in ("producer", "consumer")):
                errors.append("late_ready is not zero")
        elif check == "under_2_seconds" and record.get("duration_seconds", float("inf")) >= 2:
            errors.append("case did not finish in less than 2 seconds")
        elif check == "under_5_seconds" and record.get("duration_seconds", float("inf")) >= 5:
            errors.append("case did not finish in less than 5 seconds")
        elif check == "under_120_seconds" and record.get("duration_seconds", float("inf")) >= 120:
            errors.append("case did not finish in less than 120 seconds")
        elif check == "timeout_preserved":
            elapsed = consumer.get("first_timeout_elapsed_ms")
            if consumer.get("op_timeouts", 0) < 1 or not isinstance(elapsed, (int, float)) or not 1000 <= elapsed <= 1300:
                errors.append("first timeout was not preserved in [1000, 1300] ms")
        elif check == "measure_2_seconds":
            measure = consumer.get("measure", {})
            interval = (measure.get("t_end_ns", 0)-measure.get("t_start_ns", 0))/1e9
            if measure.get("count", 0) <= 0 or not 1.9 <= interval <= 2.3:
                errors.append("measurement interval is not in [1.9, 2.3] seconds")
        elif check == "batched_flushes":
            for role in ("producer", "consumer"):
                worker = _worker(record, role)
                if not isinstance(worker.get("flushes"), int) or worker["flushes"] >= worker.get("count", 0):
                    errors.append(f"{role}: flushes is not less than count")
        elif check == "100_sessions":
            if len((record.get("controller") or {}).get("sessions", [])) != 100:
                errors.append("controller did not complete 100 sessions")
        elif check == "fds_equal":
            controller = record.get("controller") or {}
            if controller.get("fds_at_start") is None or controller.get("fds_at_start") != controller.get("fds_at_end"):
                errors.append("controller fd count changed")
        elif check == "injected_worker_killed":
            sessions = (record.get("controller") or {}).get("sessions", [])
            worker = sessions[0].get(case["crash_role"], {}) if sessions else {}
            if worker.get("exit_kind") != "signal" or worker.get("signal") != signal.SIGKILL:
                errors.append("injected worker was not killed by SIGKILL")
        elif check == "controller_sigkill":
            if record.get("exit") != -signal.SIGKILL:
                errors.append("controller was not killed by SIGKILL")
            if case.get("requires_live") and not record.get("live"):
                errors.append("live.json is missing after workers were spawned")
        elif check == "three_fresh_sessions":
            sessions = (record.get("controller") or {}).get("sessions", [])
            if len(sessions) != 3 or [s.get("result") for s in sessions] != ["ABORTED", "OK", "OK"]:
                errors.append("expected one aborted and two fresh successful sessions")
        elif check == "signal_storm_delivered":
            event = record.get("event_evidence", {})
            first = event.get("first_signal_elapsed_seconds", 0)
            last = event.get("last_signal_elapsed_seconds", 0)
            live = event.get("live_elapsed_seconds", 0)
            if event.get("signals_sent") != 200 or first < live+0.5 or last-first < 1.9:
                errors.append("SIGUSR1 storm did not cover 200 scheduled signals over two seconds")
        elif check == "sigint_delivered":
            event = record.get("event_evidence", {})
            if event.get("signals_sent", 0) < 1:
                errors.append("SIGINT was not delivered")
        elif check == "soak_resources":
            errors.extend(validate_soak(record))
        elif check == "interop_engines":
            errors.extend(interop_errors(case, record, case.get("preset")))
        elif check == "woken_by_peer":
            errors.extend(wake_errors(case, record))
    return errors


def run_parallel(case, binary, directory, defaults):
    support = support_module()
    barrier = threading.Barrier(2)
    def one(index, arguments):
        barrier.wait()
        started = time.monotonic()
        record = support.execute_case(binary, [*defaults, *arguments], directory/f"run-{index}",
                                      timeout=case["timeout_seconds"])
        ended = time.monotonic()
        return record, started, ended
    with ThreadPoolExecutor(max_workers=2) as pool:
        futures = [pool.submit(one, index, arguments)
                   for index, arguments in enumerate(case["parallel_arguments"])]
        runs = [future.result() for future in futures]
    errors = []
    for index, (record, _, _) in enumerate(runs):
        errors.extend(f"run-{index}: {error}" for error in
                      support.validate_clean(record, expected_count=case["messages"]))
    overlap = min(run[2] for run in runs)-max(run[1] for run in runs)
    if overlap <= 0:
        errors.append("parallel run lifetimes did not overlap")
    return {"runs": [run[0] for run in runs], "overlap_seconds": max(0, overlap)}, errors


def kill_sweep_tree(pid):
    """先停止會建立新 Controller 的掃描程序，再清掉它擁有的程序群組。"""
    own_group = os.getpgrp()
    if pid <= 1 or pid == os.getpid() or pid == own_group:
        raise ValueError("Refusing to terminate the harness process group")
    try:
        os.kill(pid, signal.SIGSTOP)
    except ProcessLookupError:
        return []
    processes = {}
    for path in Path("/proc").iterdir():
        if not path.name.isdigit():
            continue
        try:
            text = (path/"stat").read_text()
            fields = text[text.rfind(")")+2:].split()
            processes[int(path.name)] = (int(fields[1]), int(fields[2]))
        except (OSError, ValueError, IndexError):
            continue
    descendants = {pid}
    while True:
        found = {child for child, (parent, _) in processes.items() if parent in descendants}
        expanded = descendants | found
        if expanded == descendants:
            break
        descendants = expanded
    groups = {processes[child][1] for child in descendants if child in processes}
    # 只送到本次後代自己建立的 group；不碰 harness 或其他祖先的 group。
    groups = {group for group in groups if group in descendants and group != own_group and group > 1}
    groups.add(pid)
    for group in sorted(groups, reverse=True):
        try:
            os.killpg(group, signal.SIGKILL)
        except ProcessLookupError:
            pass
    return sorted(groups)


def run_sweep(engine, preset, directory, timeout):
    sweep_output = directory/"sweep"
    command = [sys.executable, "-B", str(ROOT/"scripts/sweep_syscalls.py"), "--engine", engine,
               "--preset", preset, "--output-dir", str(sweep_output)]
    directory.mkdir(parents=True, exist_ok=True)
    with (directory/"sweep.stdout.bin").open("wb") as stdout, (directory/"sweep.stderr.bin").open("wb") as stderr:
        process = subprocess.Popen(command, cwd=ROOT, stdout=stdout, stderr=stderr,
                                   start_new_session=True)
        try:
            exit_code = process.wait(timeout=timeout)
        except subprocess.TimeoutExpired:
            groups = kill_sweep_tree(process.pid)
            process.wait(timeout=5)
            return {"command": command, "exit": process.returncode, "timed_out": True,
                    "cleanup_groups": groups}, ["Outer sweep timeout expired"]
    try:
        report = json.loads((sweep_output/"report.json").read_text())
    except (OSError, ValueError) as error:
        return {"command": command, "exit": exit_code}, [f"Invalid sweep report: {error}"]
    errors = []
    if exit_code != 0 or report.get("status") != "PASS":
        errors.append(f"Syscall sweep failed: exit={exit_code} status={report.get('status')}")
    if report.get("complete_coverage") is not True:
        errors.append("Syscall sweep did not cover all roles and notification modes")
    return report, errors


def run_case(case, engine, preset, directory, defaults):
    skip = large_memory_check(case)
    if skip is not None:
        return {"id": case["id"], **skip}
    started = time.monotonic()
    if case["expected"] == "sweep":
        record, errors = run_sweep(engine, preset, directory, case["timeout_seconds"])
    elif case["expected"] == "parallel_clean":
        record, errors = run_parallel(case, binary_path(engine, preset), directory, defaults)
    else:
        arguments = [*defaults, *case["arguments"]]
        if "producer_engine" in case:
            # 同語言的配對也明確指定兩個路徑，四種配對走相同的啟動方式。
            case = {**case, "preset": preset}
            arguments += ["--producer-exe", str(binary_path(case["producer_engine"], preset)),
                          "--consumer-exe", str(binary_path(case["consumer_engine"], preset))]
        record = support_module().execute_case(binary_path(engine, preset),
                    arguments, directory,
                    timeout=case["timeout_seconds"], event=case.get("event"))
        errors = check_expectations(case, record)
    result = {"id": case["id"], "scenario": case["scenario"],
              "status": "FAIL" if errors else "PASS", "errors": errors,
              "duration_seconds": round(time.monotonic()-started, 6),
              "out_dir": str(directory), "record": record}
    directory.mkdir(parents=True, exist_ok=True)
    (directory/"case.json").write_text(json.dumps(result, ensure_ascii=False, indent=2)+"\n", encoding="utf-8")
    return result


def _digest(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def load_resume_context(source_dir, hashfile, validator_source, catalog, engine, preset):
    """只接續已完成且可重新核對的案例；原始失敗與中斷資料不覆寫。"""
    source_dir = Path(source_dir).resolve()
    hashes = json.loads(Path(hashfile).read_text())
    if not isinstance(hashes, dict) or not hashes:
        raise ValueError("Resume source fingerprints are missing")
    original = Path(validator_source)
    if _digest(original) != hashes.get("scripts/test_all.py"):
        raise ValueError("Original harness does not match the saved fingerprint")
    for name, expected in hashes.items():
        if name != "scripts/test_all.py" and _digest(ROOT/name) != expected:
            raise ValueError(f"Resume source changed: {name}")
    old = ast.parse(original.read_text())
    current = ast.parse(Path(__file__).read_text())
    functions = {node.name: ast.dump(node, include_attributes=False) for node in current.body
                 if isinstance(node, (ast.FunctionDef, ast.AsyncFunctionDef))}
    for node in old.body:
        if isinstance(node, (ast.FunctionDef, ast.AsyncFunctionDef)) and node.name != "main":
            if functions.get(node.name) != ast.dump(node, include_attributes=False):
                raise ValueError(f"Resume validation function changed: {node.name}")
        elif isinstance(node, (ast.Assign, ast.AnnAssign)):
            if ast.dump(node, include_attributes=False) not in {
                    ast.dump(n, include_attributes=False) for n in current.body
                    if isinstance(n, (ast.Assign, ast.AnnAssign))}:
                raise ValueError("Resume harness configuration changed")
    cases = {case["id"]: case for case in catalog["cases"]}
    reusable = {}
    binary = binary_path(engine, preset).resolve()
    for path in sorted((source_dir/engine).glob("*/case.json")):
        result = json.loads(path.read_text())
        identifier = result.get("id")
        if identifier not in cases or result.get("scenario") != cases[identifier]["scenario"]:
            raise ValueError("Resume case does not match the catalog")
        if result.get("status") == "FAIL" or result.get("errors"):
            raise ValueError(f"Resume refuses a failed case: {identifier}")
        if result.get("status") != "PASS":
            continue
        case = cases[identifier]
        record = result["record"]
        pairs = []
        if case["expected"] == "parallel_clean":
            if len(record.get("runs", [])) != 2 or record.get("overlap_seconds", 0) <= 0:
                raise ValueError("Resume parallel evidence is incomplete")
            for i, arguments in enumerate(case["parallel_arguments"]):
                run = record["runs"][i]
                if support_module().validate_clean(run, expected_count=case["messages"]):
                    raise ValueError("Resume parallel run failed validation")
                pairs.append((run, arguments, path.parent/f"run-{i}"))
        elif case["expected"] == "sweep":
            raise ValueError("Resume does not reuse a syscall sweep")
        else:
            if check_expectations(case, record):
                raise ValueError(f"Resume case failed validation: {identifier}")
            pairs.append((record, case["arguments"], path.parent))
        for run, arguments, old_dir in pairs:
            expected = [str(binary), "run", *catalog["defaults"], *arguments, "--out-dir", str(old_dir)]
            if run.get("command") != expected:
                raise ValueError(f"Resume command changed: {identifier}")
            if not (old_dir/"result.json").is_file() or json.loads((old_dir/"result.json").read_text()) != run:
                raise ValueError(f"Resume raw result differs: {identifier}")
            for artifact in ("stdout.bin", "stderr.bin"):
                if not (old_dir/artifact).is_file():
                    raise ValueError(f"Resume artifact missing: {identifier}/{artifact}")
        reusable[identifier] = {"result": result, "source": path.parent,
                                "case_sha256": _digest(path)}
    return {"reusable": reusable, "source_dir": str(source_dir),
            "source_fingerprints": str(Path(hashfile).resolve()),
            "source_fingerprints_sha256": _digest(hashfile),
            "original_validator": str(original.resolve()), "original_validator_sha256": _digest(original)}


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--engine", choices=("c", "cpp", "rust", "all"),
                        help="Default: c. Not used by the interop suite, which runs every C/C++ pair")
    parser.add_argument("--preset", choices=("release", "asan"), default="release")
    parser.add_argument("--suite", default="smoke")
    parser.add_argument("--case", action="append", default=[], help="Match an exact ID or glob; repeatable")
    parser.add_argument("--output-dir", type=Path)
    parser.add_argument("--list", action="store_true", help="List selected cases without running processes")
    parser.add_argument("--resume-from", type=Path, help="Reuse only verified completed PASS cases")
    parser.add_argument("--resume-source-hashes", type=Path)
    parser.add_argument("--resume-validator-source", type=Path)
    args = parser.parse_args(argv)
    suites = [suite for suite in args.suite.split(",") if suite]
    if not suites or any(suite not in SUITES for suite in suites):
        parser.error("Unknown or empty suite")
    interop = "interop" in suites
    if interop and (len(suites) != 1 or args.engine is not None or args.resume_from):
        parser.error("The interop suite runs alone, without --engine or --resume-from")
    engine_name = "interop" if interop else (args.engine or "c")
    try:
        document = load_catalog()
        cases = select_cases(document, suites, args.case)
    except (OSError, ValueError) as error:
        parser.error(str(error))
    if not cases:
        parser.error("No matching cases")
    if args.list:
        print(json.dumps({"status": "LISTED", "count": len(cases),
                          "complete_coverage": not args.case, "cases": cases}, indent=2))
        return 0
    if sys.platform != "linux":
        print(json.dumps({"status": "BLOCKED", "errors": ["Run the harness in Linux/WSL"]}))
        return 2
    engines = (list(INTEROP_ENGINES) if interop else
               ["c", "cpp", "rust"] if engine_name == "all" else [engine_name])
    missing = [str(binary_path(engine, args.preset)) for engine in engines
               if not binary_path(engine, args.preset).is_file() or
               (engine == "rust" and args.preset != "release")]
    if missing:
        print(json.dumps({"status": "BLOCKED", "errors": ["Required engines or presets are unavailable"],
                          "missing": missing}))
        return 2
    run_id = datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%S.%fZ")
    output = args.output_dir.resolve() if args.output_dir else ROOT/f"test-out/{engine_name}/{run_id}"
    if output.exists() and any(output.iterdir()):
        parser.error("Output directory must be new or empty; previous evidence is preserved")
    output.mkdir(parents=True, exist_ok=True)
    resume = None
    if args.resume_from or args.resume_source_hashes or args.resume_validator_source:
        if not all((args.resume_from, args.resume_source_hashes, args.resume_validator_source)) or len(engines) != 1 or args.case:
            parser.error("Resume requires all three evidence options, one engine and the full selected suites")
        if output.is_relative_to(args.resume_from.resolve()):
            parser.error("Resume output must be outside the original evidence directory")
        try:
            resume = load_resume_context(args.resume_from, args.resume_source_hashes,
                                         args.resume_validator_source, document, engines[0], args.preset)
        except (OSError, ValueError, KeyError, TypeError) as error:
            parser.error(str(error))
    results = []
    reused_count = 0
    started = time.monotonic()
    # 互通案例由 Producer 的 engine 擔任 Controller；其他 suite 是每個 engine 各跑一遍。
    plan = ([(case["producer_engine"], case) for case in cases] if interop else
            [(engine, case) for engine in engines for case in cases])
    for engine, case in plan:
        print(f"RUN engine={engine} case={case['id']}", flush=True)
        directory = output/("interop" if interop else engine)/case["id"]
        try:
            cached = resume["reusable"].get(case["id"]) if resume else None
            if cached is not None:
                shutil.copytree(cached["source"], directory)
                result = dict(cached["result"])
                result["reused_from"] = str(cached["source"])
                result["original_case_sha256"] = cached["case_sha256"]
                (directory/"case.json").write_text(json.dumps(result, indent=2)+"\n")
                reused_count += 1
            else:
                result = run_case(case, engine, args.preset, directory, document["defaults"])
        except (OSError, ValueError, KeyError, TypeError) as error:
            result = {"id": case["id"], "status": "FAIL", "errors": [str(error)], "out_dir": str(directory)}
        result["engine"] = engine
        if interop:
            result.update({key: case[key] for key in ("base_case", "producer_engine", "consumer_engine")})
        results.append(result)
        print(f"{result['status']} engine={engine} case={case['id']} "
              f"duration={result.get('duration_seconds', 0):.3f}", flush=True)
        if result["status"] == "FAIL":
            print("ERROR: " + "; ".join(result["errors"]), file=sys.stderr, flush=True)
            print(f"REPRO: {sys.executable} -B scripts/test_all.py "
                  f"{'' if interop else f'--engine {engine} '}"
                  f"--preset {args.preset} --suite {','.join(suites)} --case {case['id']}",
                  file=sys.stderr, flush=True)
    passed = sum(result["status"] == "PASS" for result in results)
    failed = sum(result["status"] == "FAIL" for result in results)
    skipped = sum(result["status"] == "SKIPPED" for result in results)
    report = {"schema_version": 1, "status": "FAIL" if failed else ("SKIPPED" if not passed and skipped else "PASS"),
              "engine": engine_name, "preset": args.preset, "suites": suites,
              "complete_coverage": not args.case, "case_filters": args.case,
              "started_at": run_id, "duration_seconds": round(time.monotonic()-started, 6),
              "counts": {"passed": passed, "failed": failed, "skipped": skipped},
              "cases": results}
    report_path = output/"report.json"
    if resume is not None:
        report["resume"] = {k: v for k, v in resume.items() if k != "reusable"}
        report["resume"].update(reused_cases=reused_count, newly_executed_cases=len(results)-reused_count)
    report_path.write_text(json.dumps(report, ensure_ascii=False, indent=2)+"\n", encoding="utf-8")
    print(f"RESULT status={report['status']} passed={passed} failed={failed} skipped={skipped} report={report_path}")
    return 1 if failed else 0


if __name__ == "__main__":
    raise SystemExit(main())
