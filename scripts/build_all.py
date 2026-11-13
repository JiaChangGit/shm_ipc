#!/usr/bin/env python3
"""依目前已實作的 engine 與 preset 建置；不自動安裝工具。"""

from __future__ import annotations

import argparse
from pathlib import Path
import platform
import shlex
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
PRESETS = ("release", "asan", "tsan")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--engine", choices=("c",), required=True)
    parser.add_argument("--preset", default="release", help="Comma-separated release,asan,tsan")
    parser.add_argument("--jobs", type=int, default=4)
    args = parser.parse_args()
    presets = list(dict.fromkeys(args.preset.split(",")))
    if not presets or any(preset not in PRESETS for preset in presets):
        parser.error("--preset must contain only release,asan,tsan")
    if not 1 <= args.jobs <= 4:
        parser.error("--jobs must be in [1,4]")
    if platform.system() != "Linux":
        parser.error("Run builds in Linux/WSL; use scripts/dev.py from Windows")
    if shutil.which("cmake") is None or shutil.which("ninja") is None:
        print("BLOCKED: cmake and ninja are required; no packages were installed", file=sys.stderr)
        return 2
    for preset in presets:
        commands = (["cmake", "--preset", preset, "-S", str(ROOT / "c")],
                    ["cmake", "--build", str(ROOT / "build/c" / preset), "--parallel", str(args.jobs)])
        for command in commands:
            print("RUN " + shlex.join(command), flush=True)
            result = subprocess.run(command, cwd=ROOT, check=False)
            if result.returncode != 0:
                return result.returncode if result.returncode > 0 else 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
