#!/usr/bin/env python3
"""把三章教材的過程真的跑一次，存成網頁 web/steps.html 要用的資料。

    python3 -B scripts/build_all.py --engine c --preset release
    python3 -B scripts/record_steps.py            # 重寫 web/data/steps.json
    python3 -B scripts/record_steps.py --check    # 重跑一次，和現在的檔案比對

第 1 章走的是 model/check.py 的模型，第 2 章呼叫真的佇列，第 4 章開三個真的程序，用 strace 從外面看（Linux，要裝 strace）。
"""

import argparse
import json
import mmap
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import threading
import time

ROOT = Path(__file__).resolve().parents[1]
BINARIES = ROOT / "build/c/release"
OUTPUT = ROOT / "web/data/steps.json"
sys.path.insert(0, str(ROOT / "model"))
import check  # noqa: E402


# ---- 第 1 章：兩邊都看到舊的 ----

# 先走到這裡再開始錄：第一筆已經讀完，還沒歸還；Producer 想放第二筆，沒有空位，正要登記「我在等」。
BEFORE = """P.load state P.load head P.store slot P.store_buffer_flush slot P.store tail P.store_buffer_flush? tail P.load ne_waiters
C.load state C.load tail C.load slot P.load state P.load head P.wait.load state P.wait.load head""".split()
ORDERS = {
    "cond_plain_store": """P.store nf_waiters|C.store head|P.load nf_epoch|P.wait.load state|P.wait.load head|C.load nf_waiters
C.store_buffer_flush head|P.store_buffer_flush nf_waiters|P.futex_wait""",
    "cond_seqcst": """P.store nf_waiters|C.store head|P.load nf_epoch|P.wait.load state|P.wait.load head|C.load nf_waiters
C.fetch_add nf_epoch|C.futex_wake""",
}


def follow(config, state, wanted, optional=False):
    found = [item for item in check.successors(config, state) if item.action.startswith(wanted)]
    if not found and optional:
        return None
    if len(found) != 1:
        raise RuntimeError(f"{config.variant}: {wanted} is not one possible step here")
    if found[0].violation:
        raise RuntimeError(f"{config.variant}: {wanted}: {found[0].violation}")
    return found[0]


def model_steps(variant):
    config = check.Config(variant=variant, memory_model="TSO", capacity=1, messages=2, batch=1)
    state = check.initial_state(config)
    words = iter(BEFORE)
    for word in words:
        step = follow(config, state, f"{word.rstrip('?')} {next(words)}", optional=word.endswith("?"))
        state = step.state if step else state
    steps = [picture(config, "", state)]
    for wanted in re.split(r"[|\n]", ORDERS[variant]):
        step = follow(config, state, wanted)
        state = step.state
        if wanted != "P.wait.load state":  # 每次等待都會順便看一眼 state，和這件事無關
            steps.append(picture(config, step.action, state))
    asleep = state.actors[0].pc == check.W_SLEEP
    if asleep and any(one.actors[0].pc != check.W_SLEEP for one in reachable(config, state)):
        raise RuntimeError("somebody can still wake the Producer; this is not the mistake to show")
    if asleep is not (variant == "cond_plain_store"):
        raise RuntimeError(f"{variant}: the Producer {'sleeps' if asleep else 'does not sleep'}")
    explored = check.explore(config)
    if explored["result"] != ("FAIL" if asleep else "PASS"):
        raise RuntimeError(f"{variant}: the model says {explored['result']}")
    if not asleep:
        steps[-1]["explored"] = explored["states"]
    return steps


def reachable(config, state):
    seen, waiting = {state}, [state]
    while waiting:
        for item in check.successors(config, waiting.pop()):
            if item.state not in seen:
                seen.add(item.state)
                waiting.append(item.state)
    return seen


def picture(config, action, state):
    names = {check.HEAD: "head", check.NFW: "nf_waiters", check.NF: "nf_epoch"}
    return {"action": action, "memory": {name: state.memory[address] for address, name in names.items()},
            "waiting": {who: [[names[address], value] for address, value in state.buffers[number]] for number, who in enumerate("PC")},
            "asleep": state.actors[0].pc == check.W_SLEEP}


# ---- 第 2 章：放好了，還沒交出去 ----

def queue_steps(story):
    result = subprocess.run([str(BINARIES / "ipc-steps"), story], capture_output=True, text=True, timeout=10, check=True)
    return [json.loads(line) for line in result.stdout.splitlines()]


# ---- 第 4 章：怎樣才算真的結束 ----

STATES = {0: "INIT", 1: "READY", 2: "RUNNING", 3: "STOPPING", 4: "DRAINING", 5: "STOPPED", 6: "ABORTED"}
FRAMES = {1: "ATTACHED", 2: "START", 3: "PRODUCER_DONE", 4: "CONSUMER_DONE", 5: "FATAL"}
FIELDS = {"state": (0x80, "<I"), "head": (0x100, "<Q"), "tail": (0x180, "<Q")}  # 位置寫在 PLAN 第 5 節


def watch(live, changes, stop):
    """另外開一個程式去看共用記憶體，哪個數字變了就記下時間。它只讀，不參加。"""
    while not live.exists():
        if stop.wait(0.0002):
            return
    controller = json.loads(live.read_text(encoding="utf-8"))["controller_pid"]
    for name in os.listdir(f"/proc/{controller}/fd"):
        path = f"/proc/{controller}/fd/{name}"
        if os.readlink(path).startswith("/memfd:"):
            with open(path, "rb") as file:
                memory = mmap.mmap(file.fileno(), 4096, mmap.MAP_SHARED, mmap.PROT_READ)
            break
    seen = {}
    while not stop.is_set():
        for name, (offset, kind) in FIELDS.items():
            value = struct.unpack_from(kind, memory, offset)[0]
            if seen.get(name) != value:
                changes.append((time.time(), name, value))
                seen[name] = value


def session(*extra):
    with tempfile.TemporaryDirectory(prefix="ipc-steps-") as folder:
        out, trace = Path(folder, "out"), Path(folder, "trace")
        changes, stop = [], threading.Event()
        watcher = threading.Thread(target=watch, args=(out / "live.json", changes, stop))
        watcher.start()
        try:
            done = subprocess.run(["strace", "-f", "-ttt", "-e", "trace=recvfrom,wait4", "-e", "signal=none", "-o", str(trace),
                                   str(BINARIES / "ipc-c"), "run", "--messages", "3", "--capacity", "4", "--producer-delay-us", "10000", "--consumer-delay-us", "40000", *extra, "--out-dir", str(out)],
                                  capture_output=True, text=True, timeout=20, check=False)
        finally:
            time.sleep(0.01)
            stop.set()
            watcher.join()
        pids = json.loads((out / "live.json").read_text(encoding="utf-8"))
        return events(changes, trace.read_text(encoding="utf-8"), pids) + [("result", done.stdout.split()[1].partition("=")[2], done.returncode)]


def events(changes, trace, pids):
    who = {str(pids["producer_pid"]): "P", str(pids["consumer_pid"]): "C", str(pids["controller_pid"]): "K"}
    found = [(when, name, STATES[value] if name == "state" else value) for when, name, value in changes]
    closed = []
    for line in trace.splitlines():
        pid, when, text = line.split(None, 2)
        frame = re.search(r'recvfrom\(\d+, "\\(\d)\\0', text)
        left = re.search(r"wait4\((\d+), \[\{(WIFEXITED|WIFSIGNALED)\(s\) && W(?:EXITSTATUS|TERMSIG)\(s\) == (\w+)", text)
        if who[pid] == "K" and re.search(r'recvfrom\(\d+, "",', text):
            closed.append(text.split(",")[0])
            if len(closed) == 1:  # 第一條斷的是 Producer 的，第二條和它收場的方式一樣，不另外列
                found.append((float(when), "eof", "P"))
        elif who[pid] == "K" and frame and int(frame[1]) >= 3:
            found.append((float(when), "frame", FRAMES[int(frame[1])]))
        elif who[pid] == "K" and left:
            found.append((float(when), f"gone{who[left[1]]}", left[3]))
    ordered = [(name, value) for _, name, value in sorted(found, key=lambda one: one[0])]
    start = ("state", "RUNNING")  # 很忙的時候可能沒看到這一眼，那一輪就和存的不一樣，會再跑一次
    return ordered[ordered.index(start) if start in ordered else 0:]


def session_steps(saved, *extra):
    """平常跑，不排順序。錄的時候，連跑兩次一樣才留下來。

    比對的時候，電腦很忙就會差一點先後，從外面看的人也可能漏看一眼。所以多跑幾次，等到和存的一樣為止。
    最後的結果不一樣就不用再等，那是真的變了。
    """
    before, now = None, None
    until = time.monotonic() + 25
    while time.monotonic() < until:
        now = session(*extra)
        if not saved:
            if now == before:
                return as_steps(now)
            before = now
        elif now[-1][1] != saved[-1]["result"] or as_steps(now) == saved:
            return as_steps(now)
    raise RuntimeError(f"the order was different every time: {now}")


def as_steps(now):
    """把一件一件發生的事，排成網頁每一步要顯示的樣子。"""
    shown, steps = {"state": "RUNNING", "head": 0, "tail": 0, "goneP": None, "goneC": None, "frame": None, "eof": None, "result": None}, []
    for name, *value in now:
        shown = {**shown, "frame": None, name: value[0]}
        steps.append({"what": name, **shown})
    while len(steps) > 1 and steps[0]["what"] in ("state", "head"):  # 開頭是剛讀到的初始值
        steps.pop(0)
    return [{**shown, **dict.fromkeys(("goneP", "goneC", "frame", "eof", "result")), "what": "", "state": "RUNNING", "head": 0, "tail": 0}, *steps]


def record(saved=None):
    return {
        "1": {"plain": model_steps("cond_plain_store"), "seqcst": model_steps("cond_seqcst")},
        "2": {"wait": queue_steps("wait"), "flush": queue_steps("flush")},
        "4": {"killed": session_steps(saved and saved["4"]["killed"], "--crash-at", "producer:AFTER_TAIL_PUBLISH:2"),
              "clean": session_steps(saved and saved["4"]["clean"])},
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--check", action="store_true", help="只比對，不改檔案")
    arguments = parser.parse_args()
    for need, there in (("build/c/release/ipc-steps", (BINARIES / "ipc-steps").is_file()), ("strace", shutil.which("strace"))):
        if not there:
            print(f"BLOCKED: {need} is missing", file=sys.stderr)
            return 3
    saved = json.loads(OUTPUT.read_text(encoding="utf-8")) if arguments.check and OUTPUT.is_file() else None
    found = record(saved)
    text = json.dumps(found, ensure_ascii=False, separators=(",", ":")).replace('{"', '\n{"') + "\n"
    if arguments.check:
        same = OUTPUT.is_file() and OUTPUT.read_text(encoding="utf-8") == text
        print("PASS: the page shows what the programs do" if same else "FAIL: run scripts/record_steps.py again")
        return 0 if same else 1
    OUTPUT.write_text(text, encoding="utf-8")
    for chapter, runs in found.items():
        for name, steps in runs.items():
            print(chapter, name, len(steps))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
