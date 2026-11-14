"""確認輸出的 corpus 確實保留 U13 影像與獨立 Python 參考變異。"""

from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
BINARY = ROOT / "build/c/fuzz/ipc-fuzz-corpus"
sys.path.insert(0, str(ROOT/"scripts"))
import ipc_pattern


@unittest.skipUnless(sys.platform == "linux" and BINARY.is_file(),
                     "Build the C fuzz preset in Linux first")
class FuzzCorpusTests(unittest.TestCase):
    def generate(self, directory):
        return subprocess.run([str(BINARY), str(directory)], cwd=ROOT, capture_output=True,
                              text=True, timeout=5, check=False)

    def test_corpus_encoding_and_u13_mutation_sequence(self):
        with tempfile.TemporaryDirectory() as temporary:
            directory=Path(temporary)/"corpus"
            result=self.generate(directory)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(len(list(directory.iterdir())), 72)
            base=(directory/"valid-state-0").read_bytes()[5:]
            self.assertEqual(len(base), 5120)
            self.assertEqual(base[:8], b"SIPC0001")
            self.assertEqual(struct.unpack_from("<II",base,0x20), (8,64))
            self.assertEqual(struct.unpack_from("<Q",base,0x180)[0], 5)
            for state in range(8):
                data=(directory/f"valid-state-{state}").read_bytes()
                self.assertEqual(data[:5],struct.pack("<IB",state,0))
                self.assertEqual(data[5:],base)
            random_state=1
            for iteration in range(64):
                after=bool(iteration&1)
                expected=bytearray(base)
                if after:
                    struct.pack_into("<I",expected,0x80,2)
                    struct.pack_into("<I",expected,0x300,1)
                    struct.pack_into("<I",expected,0x340,1)
                random_state=ipc_pattern.mix(random_state)
                for _ in range(1+(random_state&7)):
                    random_state=ipc_pattern.mix(random_state)
                    expected[random_state%len(expected)] ^= ((random_state>>32)|1)&255
                data=(directory/f"u13-seed1-{iteration:02d}-{'after' if after else 'before'}").read_bytes()
                self.assertEqual(len(data),5125)
                state=struct.unpack_from("<I",expected,0x80)[0] if after else 2
                self.assertEqual(data[:5],struct.pack("<IB",state,int(after)))
                self.assertEqual(data[5:],expected)

    def test_existing_corpus_is_not_overwritten(self):
        with tempfile.TemporaryDirectory() as temporary:
            directory=Path(temporary)/"corpus"
            self.assertEqual(self.generate(directory).returncode,0)
            before={p.name:p.read_bytes() for p in directory.iterdir()}
            result=self.generate(directory)
            self.assertNotEqual(result.returncode,0)
            self.assertIn("use a fresh directory",result.stderr)
            self.assertEqual({p.name:p.read_bytes() for p in directory.iterdir()},before)


if __name__ == "__main__":
    unittest.main()
