#!/usr/bin/env python3
"""呼叫唯讀框架來源；所有下游設定與紀錄仍寫在本專案。"""

from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
SKILLS = ("guide-learning", "trace-code", "debug-root-cause", "review-change")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("action", choices=("plan", "install", "status", "update", "rollback", "cli"))
    parser.add_argument("--source", type=Path, help="Framework checkout; default: sibling ai-general-framework")
    parser.add_argument("--apply", action="store_true", help="Apply install/update/rollback; default is preview")
    args, extra = parser.parse_known_args()
    if args.action != "cli" and extra:
        parser.error(f"unrecognized arguments: {' '.join(extra)}")
    if args.action == "cli" and args.apply:
        parser.error("pass CLI arguments after --, including any --apply")
    if args.apply and args.action not in {"install", "update", "rollback"}:
        parser.error("--apply is only valid for install/update/rollback")
    source = args.source
    if source is None:
        manifest = ROOT / ".agf" / "manifest.json"
        if manifest.is_file():
            source = Path(json.loads(manifest.read_text(encoding="utf-8"))["source"])
        else:
            source = ROOT.parent / "ai-general-framework"
    source = source.resolve()
    script = source / "scripts" / "agf.py"
    if not script.is_file():
        print(f"ERROR: framework source not found: {script}; use --source PATH", file=sys.stderr)
        return 2
    if args.action == "cli":
        command_args = extra[1:] if extra[:1] == ["--"] else extra
    else:
        command_args = ["project", args.action, "--target", str(ROOT), "--source", str(source)]
        if args.action in {"plan", "install", "update"}:
            command_args += ["--tools", "shared"]
            for host in ("codex", "claude", "opencode"):
                command_args += ["--host", host]
            for skill in SKILLS:
                command_args += ["--skill", skill]
        if args.apply:
            command_args.append("--apply")
    env = os.environ.copy()
    env["PYTHONDONTWRITEBYTECODE"] = "1"
    return subprocess.run([sys.executable, "-B", str(script), *command_args], cwd=ROOT,
                          env=env, check=False).returncode


if __name__ == "__main__":
    raise SystemExit(main())
