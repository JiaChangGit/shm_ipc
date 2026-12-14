"""Workspace 檢查器應支援將報告寫到指定位置。"""

import importlib.util
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
SPEC = importlib.util.spec_from_file_location("check_workspace", ROOT / "scripts/check_workspace.py")
CHECK_WORKSPACE = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(CHECK_WORKSPACE)


class CheckWorkspaceTests(unittest.TestCase):
    def test_report_path_is_relative_inside_repository_including_default(self):
        default_output = ROOT / "reports" / "workspace.json"
        self.assertEqual(CHECK_WORKSPACE.report_path(default_output), "reports/workspace.json")

    def test_report_path_is_resolved_outside_repository(self):
        with tempfile.TemporaryDirectory() as temporary:
            output = Path(temporary) / "workspace.json"
            self.assertEqual(CHECK_WORKSPACE.report_path(output), str(output.resolve()))

    def test_output_option_writes_and_reports_the_selected_path(self):
        with tempfile.TemporaryDirectory() as temporary:
            output = Path(temporary) / "workspace.json"
            result = subprocess.run(
                [sys.executable, "-B", str(ROOT / "scripts/check_workspace.py"), "--output", str(output)],
                cwd=ROOT, capture_output=True, text=True, check=False)

            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertTrue(output.is_file())
            self.assertEqual(json.loads(result.stdout)["report"], str(output))


if __name__ == "__main__":
    unittest.main()
