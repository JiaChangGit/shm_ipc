"""核對 C 命令介面與獨立 Python 參考值，並檢查會造成空跑或溢位的輸入。"""

from pathlib import Path
import subprocess
import sys
import unittest

ROOT = Path(__file__).resolve().parents[1]
BINARY = ROOT / "build/c/release/ipc-c"
sys.path.insert(0, str(ROOT / "scripts"))
import ipc_pattern


@unittest.skipUnless(sys.platform == "linux" and BINARY.is_file(), "Build the C release binary in Linux first")
class CCommandTests(unittest.TestCase):
    def run_c(self, *arguments):
        return subprocess.run([str(BINARY), *arguments], cwd=ROOT, capture_output=True,
                              text=True, check=False, timeout=5)

    def test_pattern_cli_matches_python_reference(self):
        inputs = [(seed, seq, maximum, varlen)
                  for seed, seq, maximum, varlen, _, _ in ipc_pattern.GOLDEN_VECTORS]
        inputs.append((ipc_pattern.U64_MAX, ipc_pattern.U64_MAX, 64, True))
        for seed, seq, maximum, varlen in inputs:
            with self.subTest(seed=seed, seq=seq, max_payload=maximum, varlen=varlen):
                arguments = ["selftest", "pattern", "--seed", str(seed), "--seq", str(seq),
                             "--max-payload", str(maximum)]
                if varlen:
                    arguments.append("--varlen")
                result = self.run_c(*arguments)
                expected = ipc_pattern.payload(seed, seq, maximum, varlen)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(result.stdout.strip(),
                                 f"len={len(expected)} fnv={ipc_pattern.fnv1a64(expected):016x}")

    def test_invalid_numeric_inputs_cannot_become_successful_noops(self):
        inputs = (("selftest", "corrupt", "--iters", "0"),
                  ("selftest", "corrupt", "--iters", "-1"),
                  ("selftest", "corrupt", "--iters", " -1"),
                  ("selftest", "pattern", "--seed", str(1 << 64)),
                  ("selftest", "pattern", "--max-payload", "63"),
                  ("selftest", "pattern", "--max-payload", "4097"),
                  ("selftest", "pattern", "--iters", "1"),
                  ("probe", "--unknown"))
        for arguments in inputs:
            with self.subTest(arguments=arguments):
                result = self.run_c(*arguments)
                self.assertEqual(result.returncode, 1, result.stderr)
                self.assertIn("ERROR:", result.stderr)


if __name__ == "__main__":
    unittest.main()
