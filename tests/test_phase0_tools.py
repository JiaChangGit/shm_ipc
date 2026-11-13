"""驗證會影響 Phase 0 放行判定的邊界；不模擬尚未存在的 IPC 引擎。"""

from pathlib import Path
import sys
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts"))
import ipc_pattern
import probe_environment


class EnvironmentParsingTests(unittest.TestCase):
    def test_memory_is_available_not_total(self):
        self.assertEqual(probe_environment.mem_available_bytes(
            "MemTotal: 99999999 kB\nMemAvailable: 2097152 kB\n"), 2 * 1024 ** 3)
        self.assertIsNone(probe_environment.mem_available_bytes("MemFree: 4000000 kB\n"))

    def test_nested_windows_mount_cannot_pass_as_linux_root(self):
        mounts = ("1 0 8:1 / / rw - ext4 /dev/sda rw\n"
                  "2 1 0:2 / /mnt/c rw - 9p C:\\134 rw\n"
                  "3 1 0:3 / /home/user/shared\\040folder rw - drvfs D: rw\n")
        linux = Path("/home/user/src/shm_ipc")
        windows = Path("/mnt/c/shm_ipc")
        shared = Path("/home/user/shared folder/shm_ipc")
        self.assertTrue(probe_environment.native_repo_path(
            linux, probe_environment.containing_mount(linux, mounts)))
        for path in (windows, shared):
            with self.subTest(path=path):
                self.assertFalse(probe_environment.native_repo_path(
                    path, probe_environment.containing_mount(path, mounts)))

    def test_unknown_mount_is_not_assumed_native(self):
        self.assertFalse(probe_environment.native_repo_path(Path("/home/user/repo"), None))

    def test_old_and_nightly_rust_do_not_satisfy_stable_requirement(self):
        versions = ("rustc 1.74.1 (abc 2023-12-01)", "rustc 1.94.0-nightly (abc 2026-01-01)")
        for version in versions:
            with self.subTest(version=version), patch.object(
                    probe_environment, "resolve_tool", return_value=("/bin/rustc", "PATH")), patch.object(
                    probe_environment, "run", return_value={"exit_code": 0, "stdout": version,
                                                            "stderr": ""}):
                self.assertEqual(probe_environment.tool_info(
                    "rustc", True, (1, 75, 0), stable=True)["status"], "FAIL")

    def test_missing_required_and_optional_tools_have_distinct_status(self):
        with patch.object(probe_environment, "resolve_tool", return_value=(None, "not found")):
            self.assertEqual(probe_environment.tool_info("rustc", True)["status"], "FAIL")
            self.assertEqual(probe_environment.tool_info("clang", False)["status"], "SKIPPED")

    def test_rust_fallback_preserves_rustup_proxy_name(self):
        with patch.object(probe_environment.shutil, "which", return_value=None), patch.object(
                probe_environment.Path, "home", return_value=Path("/home/learner")), patch.object(
                probe_environment.Path, "is_file", return_value=True), patch.object(
                probe_environment.os, "access", return_value=True):
            self.assertEqual(probe_environment.resolve_tool("rustc"),
                             ("/home/learner/.cargo/bin/rustc", "HOME/.cargo/bin fallback"))


class ReferenceBoundaryTests(unittest.TestCase):
    def test_sequence_and_timestamp_are_little_endian(self):
        data = ipc_pattern.payload(1, 0x0102030405060708, 64, timestamp_ns=0x1112131415161718)
        self.assertEqual(data[:16].hex(), "08070605040302011817161514131211")

    def test_invalid_reference_inputs_are_rejected(self):
        for value in (-1, 1 << 64, True):
            with self.subTest(value=value), self.assertRaises(ValueError):
                ipc_pattern.histogram_index(value)
        for maximum in (0, 63, 4097):
            with self.subTest(maximum=maximum), self.assertRaises(ValueError):
                ipc_pattern.payload(1, 0, maximum)


if __name__ == "__main__":
    unittest.main()
