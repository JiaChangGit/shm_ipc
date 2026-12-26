"""網頁上每一步都要是真的跑出來的，而且說明要跟得上程式。"""

import json
from pathlib import Path
import re
import subprocess
import sys
import unittest

ROOT = Path(__file__).resolve().parents[1]
BINARY = ROOT / "build/c/release/ipc-turns"
DATA = json.loads((ROOT / "web/data/turns.json").read_text(encoding="utf-8"))
WORDS = (ROOT / "web/js/words.js").read_text(encoding="utf-8")


class PageTests(unittest.TestCase):
    def test_unprotected_can_fail_and_protected_cannot(self):
        for scene, versions in DATA.items():
            with self.subTest(scene=scene):
                self.assertTrue(versions["bare"]["wrong"])
                self.assertEqual(versions["guarded"]["wrong"], [])
                self.assertIn(versions["bare"]["demo"], versions["bare"]["wrong"])

    def test_every_step_is_explained(self):
        for scene, versions in DATA.items():
            for found in versions.values():
                for step in {step for who in "KW" for step, _ in found["code"][who] if step}:
                    with self.subTest(scene=scene, step=step):
                        self.assertRegex(WORDS, rf"\n      {step}: ")
                        self.assertIn(f'case "{scene} {step}"', WORDS)

    def test_a_sentence_has_at_most_one_colon(self):
        page = re.sub(r"<[^>]+>", "\n", (ROOT / "web/index.html").read_text(encoding="utf-8"))
        for sentence in re.split(r"[。\n]", page + WORDS):
            self.assertLess(sentence.count("："), 2, sentence)


@unittest.skipUnless(sys.platform == "linux" and BINARY.is_file(), "Build the C release binary in Linux first")
class RecordedTurnsTests(unittest.TestCase):
    def test_the_page_shows_what_the_programs_do(self):
        result = subprocess.run([sys.executable, "-B", str(ROOT / "scripts/record_turns.py"), "--check"],
                                capture_output=True, text=True, timeout=60, check=False)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_a_side_that_sleeps_or_finished_cannot_move(self):
        for scene, version, order in (("sleep", "bare", "WWW"), ("count", "bare", "KKKK")):
            with self.subTest(order=order):
                result = subprocess.run([str(BINARY), scene, version, order], capture_output=True, text=True,
                                        timeout=10, check=False)
                self.assertEqual(result.returncode, 2, result.stderr)

    def test_unknown_arguments_are_refused(self):
        for arguments in (("count", "bare", "KX"), ("count", "other", "K"), ("count",)):
            with self.subTest(arguments=arguments):
                result = subprocess.run([str(BINARY), *arguments], capture_output=True, timeout=10, check=False)
                self.assertEqual(result.returncode, 64)


if __name__ == "__main__":
    unittest.main()
