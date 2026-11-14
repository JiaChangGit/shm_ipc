"""建置矩陣的缺項必須在啟動子程序前被指出。"""

from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts"))
import build_all


class BuildMatrixTests(unittest.TestCase):
    def sources(self, root, engines):
        for engine in engines:
            directory = root / engine
            directory.mkdir()
            (directory / ("Cargo.toml" if engine == "rust" else "CMakeLists.txt")).write_text("")

    def test_all_missing_engine_is_an_error_instead_of_a_partial_plan(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            self.sources(root, ["c"])
            with self.assertRaisesRegex(ValueError, "cpp/CMakeLists.txt does not exist"):
                build_all.build_commands(root, list(build_all.ENGINES), ["release"], 4)

    def test_native_presets_remain_separate_and_jobs_are_forwarded(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            self.sources(root, ["c", "cpp"])
            commands = build_all.build_commands(root, ["c", "cpp"], ["release", "asan"], 3)
            build = [c for c in commands if "--build" in c]
            self.assertEqual(len(build), 4)
            self.assertEqual({c[2] for c in build},
                             {str(root/"build"/e/p) for e in ("c", "cpp") for p in ("release", "asan")})
            self.assertTrue(all(c[-2:] == ["--parallel", "3"] for c in build))

    def test_fuzz_is_c_only_and_rust_does_not_claim_unsupported_sanitizers(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            self.sources(root, ["c", "cpp", "rust"])
            with self.assertRaisesRegex(ValueError, "only for engine c"):
                build_all.build_commands(root, ["cpp"], ["fuzz"], 4)
            with self.assertRaisesRegex(ValueError, "only the release"):
                build_all.build_commands(root, ["rust"], ["asan"], 4)
            commands = build_all.build_commands(root, ["rust"], ["release"], 2, "/tools/cargo")
            self.assertEqual(commands, [["/tools/cargo", "build", "--release", "--jobs", "2",
                                         "--manifest-path", str(root/"rust/Cargo.toml")]])


if __name__ == "__main__":
    unittest.main()
