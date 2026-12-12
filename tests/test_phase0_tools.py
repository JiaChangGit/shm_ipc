"""驗證會影響 Phase 0 放行判定的邊界；不模擬尚未存在的 IPC 引擎。"""

from pathlib import Path
import sys
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts"))
import ipc_pattern
import probe_environment


class EnvironmentParsingTests(unittest.TestCase):
    def collect_without(self, missing):
        def tool(name, required, minimum=None, stable=False):
            status = ("FAIL" if required else "SKIPPED") if name in missing else "PASS"
            return {"required": required, "status": status, "path": None if name in missing else name}

        with patch.object(probe_environment, "tool_info", side_effect=tool), \
                patch.object(probe_environment, "libfuzzer_info", return_value={
                    "required": False, "status": "SKIPPED"}), \
                patch.object(probe_environment.platform, "system", return_value="Linux"), \
                patch.object(probe_environment.platform, "machine", return_value="x86_64"), \
                patch.object(probe_environment.os, "sysconf", return_value=4096, create=True), \
                patch.object(probe_environment.os, "sched_getaffinity", return_value={0, 1}, create=True), \
                patch.object(probe_environment.sys, "byteorder", "little"), \
                patch.object(probe_environment, "native_repo_path", return_value=True), \
                patch.object(probe_environment, "read_text", return_value="MemAvailable: 4194304 kB\n"):
            return probe_environment.collect()

    def test_missing_optional_languages_and_debuggers_do_not_block_c_cpp(self):
        report = self.collect_without({"rustc", "cargo", "clang", "gdb", "strace"})
        self.assertEqual(report["status"], "PASS")
        self.assertEqual(report["failed_requirements"], [])
        for name in ("rustc", "cargo"):
            self.assertNotIn(name, report["tools"])
            self.assertFalse(report["optional_tools"][name]["required"])
            self.assertEqual(report["optional_tools"][name]["status"], "SKIPPED")

    def test_missing_ninja_blocks_the_presets_without_requiring_rust(self):
        report = self.collect_without({"ninja", "rustc", "cargo"})
        self.assertEqual(report["status"], "BLOCKED")
        self.assertEqual(report["failed_requirements"], ["ninja"])
        self.assertTrue(report["tools"]["ninja"]["required"])
        installation = report["installation_commands"][0]
        self.assertIn("ninja-build", installation)
        for optional in ("rustc", "cargo", "clang", "matplotlib", "gdb", "strace"):
            self.assertNotIn(optional, installation)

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
