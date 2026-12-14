#!/usr/bin/env python3
"""檢查目前專案的設定、文件連結、技能副本與 Python 語法。"""

from __future__ import annotations

import argparse
import ast
from datetime import datetime, timezone
import json
from pathlib import Path
import re
from urllib.parse import unquote, urlsplit

try:
    import tomllib
except ImportError:
    tomllib = None

ROOT = Path(__file__).resolve().parents[1]
EXCLUDED = {".git", ".agf", "build", "__pycache__", ".venv", "target", "test-out"}
LINK = re.compile(r"\[[^\]]*\]\(([^)\s]+)(?:\s+\"[^\"]*\")?\)")


def source_files():
    for path in sorted(ROOT.rglob("*")):
        relative = path.relative_to(ROOT)
        # bench/results 是不進版控的原始量測，和 test-out 相同；bench/report 仍要檢查。
        if (any(part in EXCLUDED for part in relative.parts) or relative.parts[:2] == ("bench", "results")
                or not path.is_file()):
            continue
        yield path


def report_path(output: Path) -> str:
    resolved = output.resolve()
    try:
        return resolved.relative_to(ROOT).as_posix()
    except ValueError:
        return str(resolved)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Check workspace files and settings.")
    parser.add_argument("--output", type=Path, default=ROOT / "reports" / "workspace.json")
    args = parser.parse_args(argv)
    checks = []
    for path in source_files():
        name = path.relative_to(ROOT).as_posix()
        try:
            if path.suffix == ".json":
                json.loads(path.read_text(encoding="utf-8"))
            elif path.suffix == ".toml":
                if tomllib is None:
                    checks.append({"path": name, "status": "SKIPPED",
                                   "reason": "TOML parsing requires Python 3.11+"})
                    continue
                tomllib.loads(path.read_text(encoding="utf-8"))
            elif path.suffix == ".py":
                ast.parse(path.read_text(encoding="utf-8"), filename=name)
            elif path.suffix == ".md":
                content = path.read_text(encoding="utf-8")
                # 範例 code fence 的文字不當成文件連結；不驗證遠端 URL 或錨點。
                text = re.sub(r"^```[^\n]*\n.*?^```\s*$", "", content, flags=re.M | re.S)
                missing = []
                for target in LINK.findall(text):
                    target = target.strip("<>")
                    parsed = urlsplit(target)
                    if parsed.scheme or parsed.netloc or not parsed.path:
                        continue
                    resolved = path.parent / unquote(parsed.path)
                    if not resolved.exists():
                        missing.append(target)
                if missing:
                    raise ValueError(f"missing local links: {missing}")
            else:
                continue
            checks.append({"path": name, "status": "PASS"})
        except (ValueError, OSError, SyntaxError) as exc:
            checks.append({"path": name, "status": "FAIL", "reason": str(exc)})

    agents = ROOT / ".agents" / "skills"
    claude = ROOT / ".claude" / "skills"
    if not agents.exists() and not claude.exists():
        checks.append({"path": "skill copies", "status": "SKIPPED",
                       "reason": "Local framework not installed; run scripts/framework.py install --apply if needed"})
    else:
        first = {p.relative_to(agents).as_posix(): p.read_bytes() for p in agents.rglob("*") if p.is_file()}
        second = {p.relative_to(claude).as_posix(): p.read_bytes() for p in claude.rglob("*") if p.is_file()}
        same = bool(first) and first == second
        checks.append({"path": "skill copies", "status": "PASS" if same else "FAIL",
                       "files_per_host": len(first)})

    failed = [c for c in checks if c["status"] == "FAIL"]
    report = {"status": "FAIL" if failed else "PASS",
              "recorded_at": datetime.now(timezone.utc).isoformat(),
              "scope": "Local file syntax, link existence and skill equality; not native host loading, remote URLs, anchors or IPC acceptance",
              "checks": checks}
    output = args.output
    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_text(json.dumps(report, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    print(json.dumps({"status": report["status"], "checks": len(checks), "failed": failed,
                      "skipped": [c for c in checks if c["status"] == "SKIPPED"],
                      "report": report_path(output)}, ensure_ascii=False))
    return 1 if failed else 0


if __name__ == "__main__":
    raise SystemExit(main())
