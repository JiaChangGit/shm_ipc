"""檢查跨環境啟動時會造成誤執行或來源搬移失敗的邊界。"""

from __future__ import annotations

import contextlib
import importlib.util
import io
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

if __name__ == "__main__" and sys.argv[1:2] == ["--dump-argv"]:
    print(json.dumps(sys.argv[2:]))
    raise SystemExit(7)

ROOT = Path(__file__).resolve().parents[1]


def load_script(name):
    spec = importlib.util.spec_from_file_location(name, ROOT / "scripts" / f"{name}.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


dev = load_script("dev")
framework = load_script("framework")


class LauncherTests(unittest.TestCase):
    def test_wsl_checkout_and_windows_drive_are_distinct(self):
        for prefix in ("\\\\wsl.localhost", "\\\\wsl$"):
            self.assertEqual(dev.wsl_location(prefix + "\\Ubuntu-26.04\\home\\user\\project space"),
                             ("Ubuntu-26.04", "/home/user/project space"))
        with self.assertRaises(ValueError):
            dev.wsl_location("C:\\src\\project")

    def test_launch_keeps_arguments_literal_and_exit_status(self):
        literals = ["plain", "two words", 'say "hi"', "*.md", "$UNSET",
                    "$(printf marker)", "back\\slash", "", "繁體中文"]
        result = subprocess.run([sys.executable, "-B", str(ROOT / "scripts" / "dev.py"),
                                 "python3", "-B", "tests/test_launchers.py", "--dump-argv", *literals],
                                capture_output=True, text=True, check=False)
        self.assertEqual(result.returncode, 7)
        self.assertEqual(json.loads(result.stdout), literals)

    def test_explicit_source_replaces_stale_manifest_source(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory) / "project"
            source = Path(directory) / "framework"
            (root / ".agf").mkdir(parents=True)
            (source / "scripts").mkdir(parents=True)
            (root / ".agf" / "manifest.json").write_text(
                json.dumps({"source": "/missing/old-framework"}), encoding="utf-8")
            (source / "scripts" / "agf.py").write_text(
                "import json,sys\n"
                "i=sys.argv.index('--source')\n"
                "print(json.dumps({'source':sys.argv[i+1]}))\n", encoding="utf-8")
            output = io.StringIO()
            # 真正執行 fixture CLI，並在子程序參數層檢查來源，不套用任何設定。
            original_run = subprocess.run
            captured = {}

            def run(*args, **kwargs):
                completed = original_run(*args, **kwargs, capture_output=True, text=True)
                captured.update(json.loads(completed.stdout))
                return completed

            with patch.object(framework, "ROOT", root), patch.object(sys, "argv", [
                    "framework.py", "plan", "--source", str(source)]), \
                    patch.object(framework.subprocess, "run", side_effect=run), \
                    contextlib.redirect_stdout(output):
                self.assertEqual(framework.main(), 0)
            self.assertEqual(Path(captured["source"]), source.resolve())


if __name__ == "__main__":
    unittest.main()
