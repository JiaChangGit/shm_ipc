"""教材一步一步看的三章，要和真的跑出來的一樣，教材裡的連結也不能斷。"""

import json
from pathlib import Path
import re
import shutil
import subprocess
import sys
import unittest

ROOT = Path(__file__).resolve().parents[1]
BINARIES = ROOT / "build/c/release"
LESSONS = ROOT / "docs/learning"
DATA = json.loads((ROOT / "web/data/steps.json").read_text(encoding="utf-8"))
WORDS = (ROOT / "web/js/stories.js").read_text(encoding="utf-8")


def anchors(path):
    """GitHub 會給每個標題的網址：去掉標點，空白換成減號，英文變小寫。"""
    text = re.sub(r"```.*?```", "", path.read_text(encoding="utf-8"), flags=re.S)
    for heading in re.findall(r"^#+ (.+)$", text, re.M):
        yield re.sub(r"[^\w\- ]", "", heading.strip().lower()).replace(" ", "-")


class LessonTests(unittest.TestCase):
    def test_the_two_runs_of_a_chapter_end_differently(self):
        plain, seqcst = (DATA["1"][run][-1] for run in ("plain", "seqcst"))
        self.assertTrue(plain["asleep"])
        self.assertFalse(seqcst["asleep"])
        self.assertEqual([step["status"] for step in DATA["2"]["wait"][-2:]], ["WOULD_BLOCK", "WOULD_BLOCK"])
        self.assertEqual(DATA["2"]["flush"][-1]["status"], "OK")
        self.assertEqual([DATA["4"][run][-1]["result"] for run in ("clean", "killed")], ["OK", "ABORTED"])

    def test_links_between_lessons_lead_somewhere(self):
        for page in sorted(LESSONS.rglob("*.md")):
            for target, anchor in re.findall(r"\]\(([^):#\s]*)#([^)\s]+)\)", page.read_text(encoding="utf-8")):
                there = (page.parent / target).resolve() if target else page
                if there.suffix == ".md":
                    with self.subTest(page=page.name, link=f"{target}#{anchor}"):
                        self.assertIn(anchor, list(anchors(there)))

    def test_links_to_the_page_name_a_recorded_chapter(self):
        for page in sorted(LESSONS.glob("*.md")):
            for chapter in re.findall(r"steps\.html#(\w+)", page.read_text(encoding="utf-8")):
                with self.subTest(page=page.name):
                    self.assertIn(chapter, DATA)

    def test_a_sentence_has_at_most_one_colon(self):
        chapters = [re.sub(r"```.*?```", "", path.read_text(encoding="utf-8"), flags=re.S)
                    for path in sorted(LESSONS.glob("phase-*.md"))]
        self.assertEqual(len(chapters), 9)
        for sentence in re.split(r"[。\n]", "\n".join([WORDS, *chapters])):
            self.assertLess(sentence.count("："), 2, sentence)


@unittest.skipUnless(sys.platform == "linux" and (BINARIES / "ipc-steps").is_file(),
                     "Build the C release binary in Linux first")
class RecordedStepsTests(unittest.TestCase):
    @unittest.skipUnless(shutil.which("strace"), "strace is not installed")
    def test_the_page_shows_what_the_programs_do(self):
        result = subprocess.run([sys.executable, "-B", str(ROOT / "scripts/record_steps.py"), "--check"],
                                capture_output=True, text=True, timeout=60, check=False)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_unknown_arguments_are_refused(self):
        for command in (["ipc-steps"], ["ipc-steps", "other"], ["ipc-store-buffer", "0"], ["ipc-store-buffer", "1", "2"]):
            with self.subTest(command=command):
                result = subprocess.run([str(BINARIES / command[0]), *command[1:]], capture_output=True, timeout=10, check=False)
                self.assertEqual(result.returncode, 64)


if __name__ == "__main__":
    unittest.main()
