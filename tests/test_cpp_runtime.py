"""讓 C++ 通過同一份程序生命週期條件；共用的只有 Python 測試。"""
from pathlib import Path
import sys
from unittest.mock import patch
import test_c_runtime as shared

BINARY=Path(__file__).resolve().parents[1]/"build/cpp/release/ipc-cpp"

class CPPRuntimeTests(shared.CRuntimeTests):
    __unittest_skip__=sys.platform!="linux" or not BINARY.is_file()
    __unittest_skip_why__="Build the C++ release binary in Linux first"

    def setUp(self):
        replacement=patch.object(shared,"BINARY",BINARY)
        replacement.start()
        self.addCleanup(replacement.stop)
        super().setUp()
