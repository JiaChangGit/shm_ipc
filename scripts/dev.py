#!/usr/bin/env python3
"""從 Windows 或 Linux 在專案的 WSL/Linux 環境執行命令。"""

from __future__ import annotations

import os
from pathlib import Path
import re
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]


def wsl_location(root: str) -> tuple[str, str]:
    """只接受 WSL UNC 路徑，避免將 Windows checkout 誤當 Linux 工作區。"""
    match = re.fullmatch(r"//(?:wsl\.localhost|wsl\$)/([^/]+)(/.*)", root.replace("\\", "/"), re.I)
    if not match:
        raise ValueError("Run this launcher from a WSL Linux checkout (\\\\wsl.localhost\\...).")
    return match.group(1), match.group(2)


def main(argv: list[str] | None = None) -> int:
    args = list(sys.argv[1:] if argv is None else argv)
    if not args or args[0] in {"-h", "--help"}:
        print("Usage: python scripts/dev.py COMMAND [ARG ...]")
        print("Example: python scripts/dev.py python3 scripts/probe_environment.py")
        return 0 if args else 2
    if args[0] == "--":
        args.pop(0)
    if not args:
        print("ERROR: a command is required", file=sys.stderr)
        return 2
    env = os.environ.copy()
    env["PYTHONDONTWRITEBYTECODE"] = "1"
    if os.name == "nt":
        try:
            distro, linux_root = wsl_location(str(ROOT))
        except ValueError as exc:
            print(f"ERROR: {exc}", file=sys.stderr)
            return 2
        # 不經 shell 拼接命令；由 Linux 端同一個 launcher 補齊工具 PATH。
        command = ["wsl.exe", "-d", distro, "--cd", linux_root, "--exec", "python3", "-B",
                   f"{linux_root}/scripts/dev.py", *args]
    else:
        cargo_bin = str(Path.home() / ".cargo" / "bin")
        env["PATH"] = cargo_bin + os.pathsep + env.get("PATH", "")
        command = args
    try:
        return subprocess.run(command, cwd=ROOT, env=env, check=False).returncode
    except OSError as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return 127


if __name__ == "__main__":
    raise SystemExit(main())
