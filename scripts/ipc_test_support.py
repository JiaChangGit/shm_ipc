"""測試程序的啟動、取證與共用結果檢核；不修改 engine 的等待策略。"""

from __future__ import annotations

import json
import math
import os
from pathlib import Path
import signal
import subprocess
import time

ROOT = Path(__file__).resolve().parents[1]


def _json_file(path: Path):
    return json.loads(path.read_text(encoding="utf-8"))


def _worker_sample(pid: int, elapsed: float) -> dict:
    base = Path(f"/proc/{pid}")
    fields = (base / "smaps_rollup").read_text().splitlines()
    pss = next(int(line.split()[1]) for line in fields if line.startswith("Pss:"))
    return {"pid": pid, "elapsed_seconds": elapsed,
            "fd_count": len(list((base / "fd").iterdir())), "pss_kb": pss}


def _owned_worker(pid, group: int) -> int:
    if type(pid) is not int or pid <= 0 or os.getpgid(pid) != group:
        raise ValueError("Worker PID is outside the harness-owned process group")
    return pid


def _group_members(group: int) -> set[int]:
    result = set()
    for path in Path("/proc").iterdir():
        if not path.name.isdigit():
            continue
        try:
            text = (path / "stat").read_text()
            fields = text[text.rfind(")") + 2:].split()
            if int(fields[2]) == group and int(path.name) != group:
                result.add(int(path.name))
        except (OSError, ValueError, IndexError):
            continue
    return result


def _pids(record: dict) -> set[int]:
    result = set()
    live = record.get("live") or {}
    if not isinstance(live, dict):
        live = {}
    for name in ("producer_pid", "consumer_pid"):
        if type(live.get(name)) is int and live[name] > 0:
            result.add(live[name])
    controller = record.get("controller")
    sessions = controller.get("sessions", []) if isinstance(controller, dict) else []
    for session in sessions if isinstance(sessions, list) else []:
        if not isinstance(session, dict):
            continue
        for role in ("producer", "consumer"):
            status = session.get(role, {})
            pid = status.get("pid") if isinstance(status, dict) else None
            if type(pid) is int and pid > 0:
                result.add(pid)
    return result


def execute_case(binary: Path, arguments: list[str], out_dir: Path,
                 timeout: float, event: str | None = None) -> dict:
    if event not in (None, "signal_storm", "sigint", "soak"):
        raise ValueError(f"Unknown event: {event}")
    if timeout <= 0:
        raise ValueError("timeout must be positive")
    soak_duration = 0.0
    if event == "soak":
        try:
            if arguments.count("--duration-s") != 1:
                raise ValueError
            duration = float(arguments[arguments.index("--duration-s") + 1])
            warmup = 0.0
            for index, argument in enumerate(arguments):
                if argument == "--warmup-s":
                    warmup = float(arguments[index + 1])
            soak_duration = duration + warmup
            if (not math.isfinite(duration) or duration <= 0
                    or not math.isfinite(warmup) or warmup < 0
                    or not math.isfinite(soak_duration)):
                raise ValueError
        except (ValueError, IndexError):
            raise ValueError("soak requires a positive finite --duration-s and "
                             "a nonnegative finite --warmup-s") from None
    out_dir = Path(out_dir).resolve()
    out_dir.mkdir(parents=True, exist_ok=True)
    if any(out_dir.iterdir()):
        raise ValueError(f"Refusing nonempty evidence directory: {out_dir}")
    command = [str(Path(binary).resolve()), "run", *arguments, "--out-dir", str(out_dir)]
    record = {"command": command, "out_dir": str(out_dir), "exit": None,
              "duration_seconds": 0.0, "timed_out": False, "cleanup": "not_needed",
              "live": None, "controller": None, "workers": {},
              "samples": {"producer": [], "consumer": []},
              "event_evidence": {"name": event, "signals_sent": 0},
              "errors": [], "artifact_errors": [], "process_presence": {}}
    started = time.monotonic()
    # 用啟動前的時基保守截止；到期時 worker 可已結束，但 Controller 仍在收尾。
    soak_deadline = started + soak_duration
    live_at = None
    next_signal = 0.0
    next_sample = None
    proc = None
    env = os.environ.copy()
    env.setdefault("ASAN_OPTIONS", "detect_leaks=1:abort_on_error=1")
    env.setdefault("UBSAN_OPTIONS", "halt_on_error=1:print_stacktrace=1")
    stdout_path, stderr_path = out_dir / "stdout.bin", out_dir / "stderr.bin"
    try:
        with stdout_path.open("wb") as stdout, stderr_path.open("wb") as stderr:
            proc = subprocess.Popen(command, cwd=ROOT, stdout=stdout, stderr=stderr,
                                    start_new_session=True, env=env)
            record["controller_pid"] = proc.pid
            while proc.poll() is None:
                now = time.monotonic()
                if record["live"] is None:
                    try:
                        record["live"] = _json_file(out_dir / "live.json")
                        live_at = now
                        next_signal = now + 0.5
                        next_sample = now + 10.0
                        record["event_evidence"]["live_elapsed_seconds"] = now - started
                    except (OSError, ValueError):
                        pass
                if live_at is not None:
                    if event == "sigint" and now >= live_at + 0.2 and not record["event_evidence"]["signals_sent"]:
                        proc.send_signal(signal.SIGINT)
                        record["event_evidence"]["signals_sent"] = 1
                        record["event_evidence"]["first_signal_elapsed_seconds"] = now - started
                    elif event == "signal_storm" and next_signal <= now < live_at + 2.5 and record["event_evidence"]["signals_sent"] < 200:
                        try:
                            pid = _owned_worker(record["live"]["consumer_pid"], proc.pid)
                            os.kill(pid, signal.SIGUSR1)
                            evidence = record["event_evidence"]
                            if evidence["signals_sent"] == 0:
                                evidence["first_signal_elapsed_seconds"] = now - started
                            evidence["signals_sent"] += 1
                            evidence["last_signal_elapsed_seconds"] = now - started
                        except (ProcessLookupError, ValueError, KeyError, TypeError):
                            record["errors"].append("Consumer PID is invalid, unrelated, or exited before signal storm completed")
                            next_signal = live_at + 2.5
                        next_signal += 0.01
                    if (event == "soak" and next_sample is not None
                            and next_sample <= now < soak_deadline):
                        for role in ("producer", "consumer"):
                            try:
                                pid = _owned_worker(record["live"][f"{role}_pid"], proc.pid)
                                sample = _worker_sample(pid, now - started)
                                record["samples"][role].append(sample)
                            except (OSError, ValueError, StopIteration) as error:
                                record["errors"].append(f"Cannot sample {role}: {error}")
                        print(f"SAMPLE soak elapsed={now-started:.1f}s", flush=True)
                        next_sample += 10.0
                if now - started >= timeout:
                    record["timed_out"] = True
                    record["errors"].append("Outer timeout expired")
                    record["cleanup"] = "process_group_sigkill"
                    try:
                        os.killpg(proc.pid, signal.SIGKILL)
                    except ProcessLookupError:
                        pass
                    break
                time.sleep(0.005)
            record["exit"] = proc.wait(timeout=5)
    except (OSError, subprocess.TimeoutExpired) as error:
        record["errors"].append(f"Execution failed: {error}")
    finally:
        if proc is not None and proc.poll() is None:
            record["cleanup"] = "process_group_sigkill"
            try:
                os.killpg(proc.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
            record["exit"] = proc.wait(timeout=5)
    exited_at = time.monotonic()
    record["duration_seconds"] = exited_at - started
    for key, name in (("live", "live.json"), ("controller", "controller.json")):
        try:
            record[key] = _json_file(out_dir / name)
        except (OSError, ValueError) as error:
            record["artifact_errors"].append(f"{name}: {error}")
    for path in sorted(out_dir.glob("*.s*.json")):
        try:
            role, index, _ = path.name.split(".")
            record["workers"].setdefault(index[1:], {})[role] = _json_file(path)
        except (OSError, ValueError) as error:
            record["artifact_errors"].append(f"{path.name}: {error}")
    pids = _pids(record)
    if proc is not None:
        members = _group_members(proc.pid)
        pids.update(members)
        record["group_members_after_controller_exit"] = sorted(members)
    # Controller 被殺後由 PDEATHSIG 終止 worker；先量測，再做失敗後清理。
    if record["exit"] is not None and record["exit"] < 0:
        while any(Path(f"/proc/{pid}").exists() for pid in pids) and time.monotonic() - exited_at < 2:
            time.sleep(0.005)
    record["worker_reap_elapsed_seconds"] = time.monotonic() - exited_at
    record["process_presence"] = {str(pid): Path(f"/proc/{pid}").exists() for pid in sorted(pids)}
    if any(record["process_presence"].values()) and proc is not None:
        record["cleanup"] = "survivors_detected_then_process_group_sigkill"
        try:
            os.killpg(proc.pid, signal.SIGKILL)
        except ProcessLookupError:
            pass
    record["stdout"] = str(stdout_path)
    record["stderr"] = str(stderr_path)
    (out_dir / "result.json").write_text(json.dumps(record, indent=2) + "\n")
    return record


def _base_errors(record: dict) -> list[str]:
    errors = list(record.get("errors", []))
    if record.get("timed_out"):
        errors.append("Run timed out")
    if any(record.get("process_presence", {}).values()):
        errors.append("Worker processes survived")
    return errors


def _clean_session(record: dict, session: dict, expected_count: int | None) -> list[str]:
    errors = []
    if not isinstance(session, dict):
        return ["Invalid session object"]
    index = str(session.get("index"))
    workers = record.get("workers", {}).get(index, {})
    if session.get("result") != "OK" or session.get("abort_reason") != 0:
        errors.append(f"Session {index} is not clean")
    counts, sizes = [], []
    initial = session.get("initial_position")
    for role in ("producer", "consumer"):
        worker = workers.get(role)
        if not isinstance(worker, dict):
            errors.append(f"Missing {role}.s{index}.json")
            continue
        status = session.get(role, {})
        if not isinstance(status, dict):
            errors.append(f"Invalid {role} process status")
            status = {}
        if status.get("exit_kind") != "exit" or status.get("exit_code") != 0 or status.get("signal") != 0:
            errors.append(f"Session {index} {role} did not exit cleanly")
        if worker.get("status") != "OK" or worker.get("role") != role:
            errors.append(f"Session {index} {role} stats are not OK")
        count, size = worker.get("count"), worker.get("bytes")
        if type(count) is not int or count < 0 or type(size) is not int or size < 0:
            errors.append(f"Invalid {role} counts")
            continue
        counts.append(count)
        sizes.append(size)
        verify = worker.get("verify", {})
        if not isinstance(verify, dict) or any(type(verify.get(name)) is not int or verify[name] != 0
                                             for name in ("gaps", "dups", "corrupt", "len_errors")):
            errors.append(f"Session {index} {role} verify counters are not zero")
        if expected_count is not None and count != expected_count:
            errors.append(f"Session {index} {role} count {count} != {expected_count}")
        if count and type(initial) is int:
            if worker.get("first_seq") != initial or worker.get("last_seq") != initial + count - 1:
                errors.append(f"Session {index} {role} sequence bounds mismatch")
        measure = worker.get("measure", {})
        if not isinstance(measure, dict):
            measure = {}
        if type(measure.get("count")) is not int or not 0 <= measure["count"] <= count:
            errors.append(f"Session {index} {role} measure count invalid")
        if "--latency" in record.get("command", []) and role == "consumer":
            try:
                entries, after_entries = worker["latency_hist"], worker["latency_hist_after_wait"]
                for values in (entries, after_entries):
                    if not isinstance(values, list) or any(not isinstance(row, list) or len(row) != 2
                        or type(row[0]) is not int or not 0 <= row[0] < 496
                        or type(row[1]) is not int or row[1] <= 0 for row in values):
                        raise ValueError("Invalid histogram entries")
                    if len({row[0] for row in values}) != len(values):
                        raise ValueError("Duplicate histogram buckets")
                hist = dict(entries)
                after = dict(after_entries)
                if sum(hist.values()) != measure.get("count") or any(v > hist.get(k, 0) for k, v in after.items()):
                    errors.append("Latency sample counts mismatch")
            except (KeyError, TypeError, ValueError):
                errors.append("Invalid latency histogram")
    if len(counts) == 2:
        if counts[0] != counts[1] or sizes[0] != sizes[1]:
            errors.append(f"Session {index} transfer totals mismatch")
        if type(initial) is not int or session.get("head_final") != initial + counts[0] or session.get("tail_final") != initial + counts[0]:
            errors.append(f"Session {index} final positions mismatch")
    return errors


def validate_clean(record: dict, expected_count: int | None = None) -> list[str]:
    errors = _base_errors(record)
    if record.get("exit") != 0:
        errors.append(f"Expected exit 0, got {record.get('exit')}")
    controller = record.get("controller")
    if not isinstance(controller, dict):
        return errors + ["Missing controller.json"]
    live = record.get("live")
    if not isinstance(live, dict) or any(type(live.get(key)) is not int or live[key] <= 0
                                        for key in ("controller_pid", "producer_pid", "consumer_pid")):
        errors.append("Missing or invalid live.json")
    if controller.get("fds_at_start") != controller.get("fds_at_end") or type(controller.get("fds_at_start")) is not int:
        errors.append("Controller fd counts mismatch or missing")
    sessions = controller.get("sessions")
    if not isinstance(sessions, list) or not sessions:
        return errors + ["Missing controller sessions"]
    for session in sessions:
        errors += _clean_session(record, session, expected_count)
    if any(not isinstance(s, dict) for s in sessions) or [s.get("index") for s in sessions] != list(range(len(sessions))):
        errors.append("Session indexes are not contiguous")
    expected_sessions = 1
    command = record.get("command", [])
    if "--sessions" in command:
        expected_sessions = int(command[command.index("--sessions") + 1])
    if len(sessions) != expected_sessions:
        errors.append("Session report count mismatch")
    return errors


def validate_aborted(record: dict, reason: int | None = 1,
                     fresh_counts: int | None = None) -> list[str]:
    errors = _base_errors(record)
    if record.get("exit") != 2:
        errors.append(f"Expected exit 2, got {record.get('exit')}")
    controller = record.get("controller")
    if not isinstance(controller, dict):
        return errors + ["Missing controller.json"]
    if type(controller.get("fds_at_start")) is not int or controller.get("fds_at_start") != controller.get("fds_at_end"):
        errors.append("Controller fd counts mismatch")
    sessions = controller.get("sessions", [])
    if not isinstance(sessions, list) or not sessions or not isinstance(sessions[0], dict) or sessions[0].get("result") != "ABORTED":
        return errors + ["First session did not abort"]
    if sessions[0].get("abort_reason") not in range(1, 8):
        errors.append("Invalid abort reason")
    if reason is not None and sessions[0].get("abort_reason") != reason:
        errors.append(f"Expected abort reason {reason}")
    for session in sessions[1:]:
        errors += _clean_session(record, session, fresh_counts)
    command = record.get("command", [])
    expected_sessions = int(command[command.index("--sessions") + 1]) if "--sessions" in command else 1
    if len(sessions) != expected_sessions or any(not isinstance(s, dict) for s in sessions) or [s.get("index") for s in sessions] != list(range(len(sessions))):
        errors.append("Session report count or indexes mismatch")
    return errors


def validate_controller_crash(record: dict) -> list[str]:
    errors = _base_errors(record)
    if record.get("exit") != -signal.SIGKILL:
        errors.append(f"Controller was not killed by SIGKILL: {record.get('exit')}")
    if record.get("worker_reap_elapsed_seconds", 3) > 2:
        errors.append("Worker disappearance exceeded two seconds")
    return errors
