#!/usr/bin/env python3
"""把兩個程式的每一種走法都真的跑一次，存成網頁 web/ 要用的資料。

    python3 -B scripts/build_all.py --engine c --preset release
    python3 -B scripts/record_turns.py            # 重寫 web/data/turns.json
    python3 -B scripts/record_turns.py --check    # 重跑一次，和現在的檔案比對
"""

import argparse
import json
from pathlib import Path
import re
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
BINARY = ROOT / "build/c/release/ipc-turns"
SOURCE = ROOT / "c/tests/turns.c"
OUTPUT = ROOT / "web/data/turns.json"
# 示範用的順序。沒有保護的一定要走到出錯，有保護的走類似的順序。
DEMOS = {
    ("count", "bare"): "KWKWKW", ("count", "guarded"): "KWKWKW",
    ("sleep", "bare"): "WKKW", ("sleep", "guarded"): "WWKKKWWWW",
    ("length", "bare"): "WKWK", ("length", "guarded"): "WKWWK",
}


def run(scene, version, order):
    result = subprocess.run([str(BINARY), scene, version, order], capture_output=True, text=True,
                            timeout=10, check=False)
    if result.returncode:
        raise RuntimeError(f"{scene} {version} {order}: {result.stderr.strip()}")
    return [json.loads(line) for line in result.stdout.splitlines()]


def movable(state):
    return [who for who in "KW" if state[who]["at"] not in ("done", "asleep")]


def correct(scene, version, state):
    """只看記憶體裡真的剩下什麼，不看走了哪條路。"""
    if scene == "count":
        shown = state["count"] if version == "bare" else state["put"] - state["taken"]
        return shown == sum(state["dish"])
    if scene == "sleep":
        return state["W"]["at"] == "done"
    return state["own"].endswith("No.7")


def record(scene, version):
    states, ends = {}, {}
    waiting = [""]
    while waiting:
        order = waiting.pop()
        lines = run(scene, version, order)
        for length, state in enumerate(lines):
            known = states.setdefault(order[:length], state)
            if known != state:  # 同一個順序兩次結果不同，錄下來的東西就不能信
                raise RuntimeError(f"{scene} {version} {order[:length]}: not repeatable")
        moves = movable(lines[-1])
        waiting += [order + who for who in moves]
        if not moves:
            ends[order] = correct(scene, version, lines[-1])
    demo = DEMOS[scene, version]
    if ends.get(demo) is not (version == "guarded"):
        raise RuntimeError(f"{scene} {version}: the demo order {demo} does not show what it should")
    return {"demo": demo, "orders": len(ends), "wrong": sorted(k for k, ok in ends.items() if not ok),
            "states": dict(sorted(states.items())), "code": {who: code(scene, version, who) for who in "KW"}}


def code(scene, version, who):
    """[步驟, 那一行程式]。拿掉只為了錄製才有的 step 和 note。"""
    side = {"K": "kitchen", "W": "waiter"}[who]
    text = SOURCE.read_text(encoding="utf-8")
    name = f"{scene}_{version}_{side}"
    if f"void {name}(void)" not in text:
        name = f"{scene}_{side}"
    body = re.search(rf"^static void {name}\(void\)\n{{\n(.*?)^}}", text, re.S | re.M)[1]
    lines, now = [], None
    for line in body.splitlines():
        if found := re.match(r'\s*step\("(\w+)"\);', line):
            now = found[1]
        elif not re.match(r"\s*note = ", line):
            lines.append([now if line.strip() not in ("}", "for (;;) {") else None, line[4:]])
    return lines


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--check", action="store_true", help="只比對，不改檔案")
    arguments = parser.parse_args()
    if not BINARY.is_file():
        print("BLOCKED build the C release preset first", file=sys.stderr)
        return 2
    data = {}
    for scene, version in DEMOS:
        data.setdefault(scene, {})[version] = found = record(scene, version)
        print(f"{scene:6} {version:7} orders={found['orders']} wrong={len(found['wrong'])}")
    text = json.dumps(data, ensure_ascii=False, separators=(",", ":")) + "\n"
    if arguments.check:
        same = OUTPUT.read_text(encoding="utf-8") == text
        print("PASS the page shows what the programs do" if same else "FAIL web/data/turns.json is out of date")
        return 0 if same else 1
    OUTPUT.write_text(text, encoding="utf-8")
    print(f"wrote {OUTPUT.relative_to(ROOT)}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
