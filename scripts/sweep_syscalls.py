#!/usr/bin/env python3
"""依 PLAN §13.4 掃描 L0 注入點，保留每次執行與判定的證據。"""

from __future__ import annotations

import argparse
from datetime import datetime, timezone
import json
import math
from pathlib import Path
import platform
import shlex
import signal
import sys
from typing import Any

ROOT = Path(__file__).resolve().parents[1]
ROLES = ("producer", "consumer", "controller")
MODES = ("always", "cond")
ENGINES = ("c", "cpp", "rust")
U64_MAX = (1 << 64) - 1


def sampled_targets(counter: int) -> list[int]:
    """K 是正常執行的快照；末端仍需包含 K + 5。"""
    if isinstance(counter, bool) or not isinstance(counter, int) or not 0 <= counter <= U64_MAX - 5:
        raise ValueError("sys_calls must be an unsigned integer with room for K + 5")
    end = counter + 5
    if counter <= 600:
        return list(range(1, end + 1))
    # 剩餘區間至少有 306 點，所以整數等距取樣不會產生重複。
    rest = [301 + i * (end - 301) // 299 for i in range(300)]
    return list(range(1, 301)) + rest


def binary_path(engine: str, preset: str) -> Path:
    if engine == "rust":
        return ROOT / "rust/target/release/ipc-rust"
    return ROOT / f"build/{engine}/{preset}/ipc-{engine}"


def load_support():
    # 取樣函式與其測試不需要啟動 Linux 程序。
    from ipc_test_support import execute_case, validate_aborted, validate_clean, validate_controller_crash
    return execute_case, validate_clean, validate_aborted, validate_controller_crash


def classify_result(record: dict[str, Any], role: str, support) -> list[str]:
    """注入可能尚未到達；exit 0 也必須完整核對乾淨結束。"""
    _, validate_clean, validate_aborted, validate_controller_crash = support
    errors = list(record.get("errors", []))
    if record.get("timed_out"):
        errors.append("Outer timeout expired")
        return errors
    exit_code = record.get("exit")
    if exit_code == 0:
        errors.extend(validate_clean(record, expected_count=200))
    elif exit_code == 2:
        errors.extend(validate_aborted(record, reason=None))
        duration = record.get("duration_seconds")
        if (isinstance(duration, bool) or not isinstance(duration, (int, float))
                or not math.isfinite(duration) or duration >= 5 or duration < 0):
            errors.append("Aborted run did not finish in less than 5 seconds")
    elif role == "controller" and exit_code == -signal.SIGKILL:
        errors.extend(validate_controller_crash(record))
    else:
        errors.append(f"Unexpected exit {exit_code} for syscall injection into {role}")
    return list(dict.fromkeys(errors))


def _write_report(output: Path, report: dict[str, Any]) -> None:
    temporary = output / "report.json.tmp"
    temporary.write_text(json.dumps(report, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    temporary.replace(output / "report.json")


def _counter(record: dict[str, Any], role: str) -> int:
    source = record["controller"] if role == "controller" else record["workers"]["0"][role]
    value = source["sys_calls"]
    sampled_targets(value)  # 同時驗證資料型別與可表示範圍。
    return value


def run_sweep(binary: Path, output: Path, *, engine: str = "c", preset: str = "release",
              modes: tuple[str, ...] = MODES, roles: tuple[str, ...] = ROLES,
              targets: list[int] | None = None, support=None) -> dict[str, Any]:
    if not modes or len(set(modes)) != len(modes) or not set(modes) <= set(MODES):
        raise ValueError("At least one valid, unique notify mode is required")
    if not roles or len(set(roles)) != len(roles) or not set(roles) <= set(ROLES):
        raise ValueError("At least one valid, unique role is required")
    if targets is not None and (not targets or any(type(n) is not int or not 1 <= n <= U64_MAX for n in targets)):
        raise ValueError("Target override must contain positive uint64 integers")
    if output.exists() and any(output.iterdir()):
        raise ValueError("Sweep output directory must be empty")
    if support is None:
        support = load_support()
    execute_case, validate_clean, _, _ = support
    output.mkdir(parents=True, exist_ok=True)
    report: dict[str, Any] = {
        "schema_version": 1, "suite": "sweep", "engine": engine, "preset": preset,
        "binary": str(binary), "recorded_at": datetime.now(timezone.utc).isoformat(),
        "status": "RUNNING", "complete_coverage": modes == MODES and roles == ROLES and targets is None,
        "selection": {"notify": list(modes), "roles": list(roles), "targets_override": targets},
        "baselines": {}, "cases": [], "errors": [], "tests": {"passed": 0, "failed": 0, "skipped": []},
        "limits": ["Counters are L0 wrapper snapshots and depend on scheduling.",
                   "Sampled targets do not enumerate arbitrary instruction boundaries or schedules."],
    }
    _write_report(output, report)
    for mode in modes:
        arguments = ["--capacity", "4", "--max-payload", "64", "--messages", "200",
                     "--notify", mode, "--profile", "correctness"]
        baseline = execute_case(binary, arguments, output / mode / "baseline", timeout=10.0)
        baseline_errors = list(baseline.get("errors", [])) + validate_clean(baseline, expected_count=200)
        counters: dict[str, int] = {}
        selections: dict[str, list[int]] = {}
        if not baseline_errors:
            try:
                for role in roles:
                    counters[role] = _counter(baseline, role)
                    selections[role] = list(targets) if targets is not None else sampled_targets(counters[role])
            except (KeyError, TypeError, ValueError) as error:
                baseline_errors.append(f"Invalid baseline syscall counters: {error}")
        report["baselines"][mode] = {"record": baseline, "errors": baseline_errors,
                                      "counters": counters, "targets": selections}
        if baseline_errors:
            report["status"] = "FAIL"
            report["errors"] = [f"baseline {mode}: {error}" for error in baseline_errors]
            report["tests"]["failed"] += 1
            _write_report(output, report)
            print(f"FAIL baseline notify={mode}: {'; '.join(baseline_errors)}", file=sys.stderr, flush=True)
            print("REPRODUCE " + shlex.join(baseline.get("command", [])), file=sys.stderr, flush=True)
            return report
        print("BASELINE " + json.dumps({"notify": mode, "counters": counters,
                                         "target_counts": {r: len(v) for r, v in selections.items()}}), flush=True)
        _write_report(output, report)
        for role in roles:
            for ordinal, target in enumerate(selections[role], 1):
                record = execute_case(binary, arguments + ["--crash-at-syscall", f"{role}:{target}"],
                                      output / mode / role / str(target), timeout=5.0)
                errors = classify_result(record, role, support)
                case = {"id": f"T036-{mode}-{role}-{target}", "notify": mode,
                        "role": role, "target": target, "status": "FAIL" if errors else "PASS",
                        "errors": errors, "record": record}
                report["cases"].append(case)
                report["tests"]["failed" if errors else "passed"] += 1
                if errors:
                    report["status"] = "FAIL"
                    report["errors"] = [f"{case['id']}: {error}" for error in errors]
                    _write_report(output, report)
                    print(f"FAIL {case['id']}: {'; '.join(errors)}", file=sys.stderr, flush=True)
                    print("REPRODUCE " + shlex.join(record.get("command", [])), file=sys.stderr, flush=True)
                    return report
                # 每 25 個注入點留下進度，逐點結果仍完整保留在 report。
                if ordinal % 25 == 0 or ordinal == len(selections[role]):
                    _write_report(output, report)
                    print(f"PASS notify={mode} role={role} targets={ordinal}/{len(selections[role])}", flush=True)
    report["status"] = "PASS"
    report["finished_at"] = datetime.now(timezone.utc).isoformat()
    _write_report(output, report)
    return report


def _target_option(text: str) -> list[int]:
    try:
        values = [int(part, 10) for part in text.split(",")]
    except ValueError as error:
        raise argparse.ArgumentTypeError("--targets requires comma-separated positive integers") from error
    if not values or any(value <= 0 or value > U64_MAX for value in values):
        raise argparse.ArgumentTypeError("--targets must be in [1, 2^64-1]")
    return sorted(set(values))


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--engine", choices=(*ENGINES, "all"), default="c")
    parser.add_argument("--preset", choices=("release", "asan"), default="release")
    parser.add_argument("--output-dir", type=Path)
    parser.add_argument("--notify", choices=(*MODES, "all"), default="all")
    parser.add_argument("--role", choices=(*ROLES, "all"), default="all")
    parser.add_argument("--targets", type=_target_option, help="Focused debug targets; not the full Gate")
    args = parser.parse_args(argv)
    if platform.system() != "Linux":
        parser.error("Run in Linux/WSL; use scripts/dev.py from Windows")
    modes = MODES if args.notify == "all" else (args.notify,)
    roles = ROLES if args.role == "all" else (args.role,)
    engines = ENGINES if args.engine == "all" else (args.engine,)
    stamp = datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%S.%fZ")
    output = args.output_dir or ROOT / "test-out" / args.engine / f"sweep-{stamp}"
    output = output.resolve()
    if output.exists() and (not output.is_dir() or any(output.iterdir())):
        parser.error("--output-dir must be missing or empty; earlier evidence is preserved")
    output.mkdir(parents=True, exist_ok=True)
    missing = [str(binary_path(engine, args.preset)) for engine in engines
               if not binary_path(engine, args.preset).is_file()]
    if args.preset == "asan" and "rust" in engines:
        missing.append("Rust ASan runtime is not specified by PLAN")
    if missing:
        report = {"suite": "sweep", "status": "BLOCKED", "missing": missing,
                  "tests": {"passed": 0, "failed": 0, "skipped": []}}
        _write_report(output, report)
        print(json.dumps(report), file=sys.stderr)
        return 2
    engine_reports = {}
    for engine in engines:
        destination = output if len(engines) == 1 else output / engine
        try:
            report = run_sweep(binary_path(engine, args.preset), destination,
                               engine=engine, preset=args.preset, modes=modes, roles=roles, targets=args.targets)
        except (OSError, ValueError, TypeError, KeyError) as error:
            partial = destination / "report.json"
            try:
                report = json.loads(partial.read_text(encoding="utf-8")) if partial.is_file() else {}
            except (OSError, ValueError):
                report = {}
            if not isinstance(report, dict):
                report = {}
            report.update(suite="sweep", engine=engine, status="FAIL", error=str(error))
            report.setdefault("errors", []).append(str(error))
            _write_report(destination, report)
        engine_reports[engine] = report
        if report["status"] != "PASS":
            if len(engines) > 1:
                _write_report(output, {"suite": "sweep", "status": "FAIL", "engines": engine_reports})
            return 1
    if len(engines) > 1:
        _write_report(output, {"suite": "sweep", "status": "PASS", "engines": engine_reports})
    count = sum(len(report.get("cases", [])) for report in engine_reports.values())
    complete = all(report.get("complete_coverage", False) for report in engine_reports.values())
    print(json.dumps({"status": "PASS", "suite": "sweep", "cases": count,
                      "complete_coverage": complete, "report": str(output / "report.json")}), flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
