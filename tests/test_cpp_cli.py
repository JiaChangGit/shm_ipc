"""共用命令向量，獨立檢查 C++ 執行檔，不要求 C 已建置。"""
from pathlib import Path
import sys
from unittest.mock import patch
import test_c_cli as shared

BINARY=Path(__file__).resolve().parents[1]/"build/cpp/release/ipc-cpp"

class CPPCommandTests(shared.CCommandTests):
    __unittest_skip__=sys.platform!="linux" or not BINARY.is_file()
    __unittest_skip_why__="Build the C++ release binary in Linux first"

    def setUp(self):
        replacement=patch.object(shared,"BINARY",BINARY)
        replacement.start()
        self.addCleanup(replacement.stop)
        super().setUp()
