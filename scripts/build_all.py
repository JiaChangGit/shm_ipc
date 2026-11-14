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
PRESETS = ("release", "asan", "tsan", "fuzz")
ENGINES = ("c", "cpp", "rust")


def build_commands(root: Path, engines: list[str], presets: list[str], jobs: int,
                   cargo: str = "cargo") -> list[list[str]]:
    """先檢查整組要求，避免只建好一部分卻把 all 誤當完成。"""
    commands: list[list[str]] = []
    for engine in engines:
        source = root / engine
        marker = source / ("Cargo.toml" if engine == "rust" else "CMakeLists.txt")
        if not marker.is_file():
            raise ValueError(f"{marker.relative_to(root)} does not exist; engine {engine} is not implemented")
        for preset in presets:
            if engine == "rust":
                if preset != "release":
                    raise ValueError(f"engine rust supports only the release build; requested {preset}")
                commands.append([cargo, "build", "--release", "--jobs", str(jobs),
                                 "--manifest-path", str(marker)])
            else:
                if preset == "fuzz" and engine != "c":
                    raise ValueError("the fuzz preset is defined only for engine c")
                commands.extend([
                    ["cmake", "--preset", preset, "-S", str(source)],
                    ["cmake", "--build", str(root / "build" / engine / preset),
                     "--parallel", str(jobs)]])
    return commands


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--engine", choices=(*ENGINES, "all"), required=True)
    parser.add_argument("--preset", default="release", help="Comma-separated release,asan,tsan,fuzz")
    parser.add_argument("--jobs", type=int, default=4)
    args = parser.parse_args()
    presets = list(dict.fromkeys(args.preset.split(",")))
    if not presets or any(preset not in PRESETS for preset in presets):
        parser.error("--preset must contain only release,asan,tsan,fuzz")
    if not 1 <= args.jobs <= 4:
        parser.error("--jobs must be in [1,4]")
    if platform.system() != "Linux":
        parser.error("Run builds in Linux/WSL; use scripts/dev.py from Windows")
    engines = list(ENGINES) if args.engine == "all" else [args.engine]
    cargo = shutil.which("cargo")
    if cargo is None:
        candidate = Path.home() / ".cargo/bin/cargo"
        if candidate.is_file():
            cargo = str(candidate)
    try:
        commands = build_commands(ROOT, engines, presets, args.jobs, cargo or "cargo")
    except ValueError as error:
        print(f"BLOCKED: {error}", file=sys.stderr)
        return 2
    required = []
    if any(engine in engines for engine in ("c", "cpp")):
        required.extend(("cmake", "ninja"))
    if "fuzz" in presets:
        required.append("clang")
    missing = [tool for tool in required if shutil.which(tool) is None]
    if "rust" in engines and cargo is None:
        missing.append("cargo")
    if missing:
        print("BLOCKED: missing build tools: " + ", ".join(missing)
              + "; no packages were installed", file=sys.stderr)
        return 2
    for command in commands:
        print("RUN " + shlex.join(command), flush=True)
        result = subprocess.run(command, cwd=ROOT, check=False)
        if result.returncode != 0:
            return result.returncode if result.returncode > 0 else 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
