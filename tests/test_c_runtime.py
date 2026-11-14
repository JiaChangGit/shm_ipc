"""檢查 Phase 4 的對外生命週期；完整 scenario/sweep 留給 Phase 5。"""

import json
import os
import signal
from pathlib import Path
import subprocess
import sys
import tempfile
import time
import unittest

ROOT = Path(__file__).resolve().parents[1]
BINARY = ROOT / "build/c/release/ipc-c"


@unittest.skipUnless(sys.platform == "linux" and BINARY.is_file(),
                     "Build the C release binary in Linux first")
class CRuntimeTests(unittest.TestCase):
    def invoke(self, directory, *options):
        result = subprocess.run([str(BINARY), "run", "--out-dir", str(directory), *options],
                                cwd=ROOT, capture_output=True, text=True, timeout=8,
                                check=False)
        self.assertIn(result.returncode, (0, 2), result.stdout + result.stderr)
        report = json.loads((directory / "controller.json").read_text())
        self.assertEqual(report["fds_at_start"], report["fds_at_end"])
        for session in report["sessions"]:
            for role in ("producer", "consumer"):
                pid = session[role]["pid"]
                self.assertFalse(Path(f"/proc/{pid}").exists(), f"Worker {pid} was not reaped")
        return result, report

    def check_clean(self, directory, session, count):
        self.assertEqual(session["result"], "OK")
        for role in ("producer", "consumer"):
            data = json.loads((directory / f"{role}.s{session['index']}.json").read_text())
            self.assertEqual(data["status"], "OK")
            self.assertEqual(data["count"], count)
            self.assertEqual(data["verify"], dict.fromkeys(("gaps", "dups", "corrupt", "len_errors"), 0))
            self.assertEqual(session[role]["exit_kind"], "exit")
            self.assertEqual(session[role]["exit_code"], 0)
        self.assertEqual(session["head_final"] - session["initial_position"], count)
        self.assertEqual(session["tail_final"] - session["initial_position"], count)

    def test_small_runs_and_explicit_worker_executables(self):
        with tempfile.TemporaryDirectory() as temporary:
            for mode in ("poll", "always", "cond"):
                directory = Path(temporary) / mode
                result, report = self.invoke(directory, "--messages", "1", "--notify", mode,
                                             "--producer-exe", str(BINARY),
                                             "--consumer-exe", str(BINARY),
                                             "--crash-at", f"producer:BEFORE_SLOT_WRITE:{2**64-1}")
                self.assertEqual(result.returncode, 0, result.stderr)
                self.check_clean(directory, report["sessions"][0], 1)

    def test_batch_larger_than_capacity_latency_and_u32_crossing(self):
        with tempfile.TemporaryDirectory() as temporary:
            directory = Path(temporary)
            cpu = str(min(os.sched_getaffinity(0)))
            result, report = self.invoke(directory, "--messages", "2003", "--capacity", "4",
                                         "--api", "lease", "--batch", "8", "--notify", "cond",
                                         "--varlen", "--latency", "--spin", "auto",
                                         "--initial-position", "4294967291",
                                         "--initial-epoch", "4294967280",
                                         "--cpu-producer", cpu, "--cpu-consumer", cpu)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.check_clean(directory, report["sessions"][0], 2003)
            data = json.loads((directory / "consumer.s0.json").read_text())
            self.assertEqual(sum(n for _, n in data["latency_hist"]), data["measure"]["count"])
            self.assertLessEqual(sum(n for _, n in data["latency_hist_after_wait"]),
                                 data["measure"]["count"])
            self.assertGreater(data["measure"]["count"], 0)
            self.assertLess(data["flushes"], data["count"])

    def test_aborted_session_is_followed_by_fresh_sessions(self):
        with tempfile.TemporaryDirectory() as temporary:
            directory = Path(temporary)
            result, report = self.invoke(directory, "--messages", "2003", "--sessions", "3",
                                         "--batch", "8", "--notify", "cond", "--varlen",
                                         "--crash-at", "producer:AFTER_TAIL_PUBLISH:500")
            self.assertEqual(result.returncode, 2)
            self.assertEqual(report["sessions"][0]["result"], "ABORTED")
            self.assertEqual(report["sessions"][0]["abort_reason"], 1)
            for session in report["sessions"][1:]:
                self.check_clean(directory, session, 2003)

    def test_perf_varlen_rate_burst_and_delays(self):
        with tempfile.TemporaryDirectory() as temporary:
            directory = Path(temporary)
            result, report = self.invoke(directory, "--messages", "103", "--profile", "perf",
                                         "--varlen", "--rate", "10000", "--burst", "16",
                                         "--burst-gap-us", "100", "--producer-delay-us", "10",
                                         "--producer-delay-every", "7", "--consumer-delay-us", "10",
                                         "--consumer-delay-every", "5")
            self.assertEqual(result.returncode, 0, result.stderr)
            self.check_clean(directory, report["sessions"][0], 103)

    def test_watchdog_and_first_worker_syscall_failure(self):
        with tempfile.TemporaryDirectory() as temporary:
            for name, options, reason in (
                ("watchdog", ["--watchdog-s", "0.1", "--rate", "1"], 4),
                ("syscall", ["--crash-at-syscall", "consumer:1"], 1),
            ):
                result, report = self.invoke(Path(temporary)/name, "--messages", "100", *options)
                self.assertEqual(result.returncode, 2, result.stderr)
                self.assertEqual(report["sessions"][0]["abort_reason"], reason)

    def test_worker_crash_points_abort_without_survivors(self):
        points = {"producer": ("BEFORE_SLOT_WRITE", "BEFORE_TAIL_PUBLISH", "AFTER_TAIL_PUBLISH",
                               "AFTER_WAKE", "BEFORE_WAIT"),
                  "consumer": ("BEFORE_SLOT_READ", "BEFORE_HEAD_RELEASE", "AFTER_HEAD_RELEASE",
                               "AFTER_WAKE", "BEFORE_WAIT")}
        with tempfile.TemporaryDirectory() as temporary:
            for role, names in points.items():
                for point in names:
                    with self.subTest(role=role, point=point):
                        count=1 if point=="BEFORE_WAIT" else 3
                        options=["--messages", "103", "--capacity", "4", "--notify", "cond",
                                 "--batch", "8", "--crash-at", f"{role}:{point}:{count}"]
                        if point=="BEFORE_WAIT":
                            options += ["--consumer-delay-us" if role=="producer" else "--producer-delay-us",
                                        "1000"]
                        directory=Path(temporary)/f"{role}-{point}"
                        result, report=self.invoke(directory,*options)
                        self.assertEqual(result.returncode, 2, result.stderr)
                        session=report["sessions"][0]
                        self.assertEqual(session["abort_reason"], 1)
                        self.assertEqual(session[role]["exit_kind"], "signal")
                        self.assertEqual(session[role]["signal"], signal.SIGKILL)

    def test_done_does_not_hide_nonzero_exit(self):
        with tempfile.TemporaryDirectory() as temporary:
            directory = Path(temporary)
            fixture = directory / "done_then_fail.py"
            fixture.write_text("#!/usr/bin/python3\nimport socket,struct,sys\n"
                               "s=socket.socket(fileno=3)\n"
                               "s.send(struct.pack('<IIQ',1,0,0))\n"
                               "assert len(s.recv(16))==16\n"
                               "s.send(struct.pack('<IIQ',3,0,0))\nsys.exit(7)\n")
            fixture.chmod(0o700)
            result, report = self.invoke(directory, "--messages", "1", "--producer-exe", str(fixture))
            self.assertEqual(result.returncode, 2)
            session = report["sessions"][0]
            self.assertEqual(session["abort_reason"], 1)
            self.assertEqual(session["producer"]["exit_code"], 7)

    def test_sigint_aborts_and_reaps_workers(self):
        with tempfile.TemporaryDirectory() as temporary:
            directory = Path(temporary)
            child = subprocess.Popen([str(BINARY), "run", "--out-dir", temporary,
                                      "--messages", "1000000", "--rate", "10"],
                                     stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
            try:
                deadline = time.monotonic()+2
                while not (directory/"live.json").exists() and time.monotonic()<deadline:
                    time.sleep(0.005)
                self.assertTrue((directory/"live.json").exists())
                child.send_signal(signal.SIGINT)
                stdout, stderr = child.communicate(timeout=5)
                self.assertEqual(child.returncode, 2, stdout+stderr)
                report = json.loads((directory/"controller.json").read_text())
                self.assertEqual(report["sessions"][0]["abort_reason"], 5)
                for role in ("producer", "consumer"):
                    pid = report["sessions"][0][role]["pid"]
                    self.assertFalse(Path(f"/proc/{pid}").exists())
            finally:
                if child.poll() is None:
                    child.kill()
                    child.communicate(timeout=3)

    def test_controller_crash_leaves_no_live_workers(self):
        with tempfile.TemporaryDirectory() as temporary:
            for point in ("AFTER_CREATE", "AFTER_SPAWN", "AFTER_ATTACHED", "RUNNING", "DRAINING"):
                with self.subTest(point=point):
                    directory=Path(temporary)/point
                    result = subprocess.run([str(BINARY), "run", "--out-dir", str(directory),
                                             "--messages", "100", "--crash-at", f"controller:{point}:0"],
                                            capture_output=True, text=True, check=False, timeout=5)
                    self.assertEqual(result.returncode, -signal.SIGKILL, result.stderr)
                    if (directory/"live.json").exists():
                        live=json.loads((directory/"live.json").read_text())
                        pids=[live["producer_pid"],live["consumer_pid"]]
                        deadline=time.monotonic()+2
                        while any(Path(f"/proc/{pid}").exists() for pid in pids) and time.monotonic()<deadline:
                            time.sleep(0.005)
                        for pid in pids:
                            self.assertFalse(Path(f"/proc/{pid}").exists(), f"Worker {pid} survived {point}")

    def test_worker_rejects_missing_inherited_descriptors(self):
        with tempfile.TemporaryDirectory() as temporary:
            result = subprocess.run([str(BINARY), "worker", "--role", "producer",
                                     "--generation", "00"*16, "--parent-pid", str(os.getpid()),
                                     "--session-index", "0", "--messages", "1", "--out-dir", temporary],
                                    capture_output=True, text=True, check=False, timeout=3)
            self.assertEqual(result.returncode, 4, result.stderr)

    def test_invalid_run_cannot_start_workers(self):
        with tempfile.TemporaryDirectory() as temporary:
            invalid = [("--messages", "0"), ("--duration-s", "nan"),
                       ("--duration-s", "inf"), ("--messages", "1", "--duration-s", "1"),
                       ("--messages", "1", "--warmup-s", "1"),
                       ("--messages", "1", "--initial-position", str(2**64-1)),
                       ("--messages", "1", "--capacity", "3"),
                       ("--messages", "1", "--op-timeout-ms", str(2**64-1)),
                       ("--messages", "1", "--hook", "packed_hot=1"),
                       ("--messages", "1", "--crash-at", "producer:UNKNOWN:1")]
            for options in invalid:
                with self.subTest(options=options):
                    result = subprocess.run([str(BINARY), "run", "--out-dir", temporary, *options],
                                            capture_output=True, text=True, check=False, timeout=2)
                    self.assertEqual(result.returncode, 1, result.stderr)
                    self.assertIn("ERROR:", result.stderr)
                    self.assertFalse((Path(temporary)/"live.json").exists())


if __name__ == "__main__":
    unittest.main()
