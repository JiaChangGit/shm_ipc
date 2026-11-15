"""保留七個 soak 取樣回歸測試的實際 stdout、stderr 與受測來源。"""

import hashlib
import json
from pathlib import Path
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[3]
OUT = Path(__file__).resolve().parent
if (OUT / "result.json").exists():
    raise SystemExit("Refusing to overwrite existing regression evidence")
argv = [sys.executable, "-B", "-c",
        "import sys, unittest; sys.path.insert(0, 'tests'); "
        "suite=unittest.defaultTestLoader.loadTestsFromName('test_ipc_support.SoakSamplingTests'); "
        "result=unittest.TextTestRunner(verbosity=2).run(suite); "
        "raise SystemExit(not result.wasSuccessful())"]
started = time.monotonic()
completed = subprocess.run(argv, cwd=ROOT, capture_output=True)
duration = time.monotonic() - started
(OUT / "stdout.bin").write_bytes(completed.stdout)
(OUT / "stderr.bin").write_bytes(completed.stderr)
sources = {}
for relative in ("scripts/ipc_test_support.py", "tests/test_ipc_support.py"):
    data = (ROOT / relative).read_bytes()
    saved = OUT / Path(relative).name
    saved.write_bytes(data)
    sources[relative] = {"sha256": hashlib.sha256(data).hexdigest(),
                         "snapshot": saved.name}
record = {"argv": argv, "cwd": str(ROOT), "exit_code": completed.returncode,
          "duration_seconds": duration, "stdout": "stdout.bin", "stderr": "stderr.bin",
          "test_count": 7, "sources": sources,
          "scope": "Mocked clock/process; no IPC engine sessions"}
(OUT / "result.json").write_text(json.dumps(record, indent=2) + "\n")
sys.stdout.buffer.write(completed.stdout)
sys.stderr.buffer.write(completed.stderr)
raise SystemExit(completed.returncode)
