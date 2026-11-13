#!/usr/bin/env python3
"""檢查 PLAN §3.1 環境；不安裝套件，也不宣稱已通過後續語言能力探測。"""

from __future__ import annotations

import argparse
from datetime import datetime, timezone
import importlib.util
import json
import os
from pathlib import Path
import platform
import re
import shutil
import subprocess
import sys
import tempfile

REPO_ROOT = Path(__file__).resolve().parents[1]
MIN_MEMORY_BYTES = 2 * 1024 ** 3
NATIVE_FILESYSTEMS = {"ext2", "ext3", "ext4", "btrfs", "xfs", "zfs", "f2fs", "overlay", "tmpfs"}
INSTALL_COMMAND = ("sudo apt-get update && sudo apt-get install -y build-essential cmake "
                   "ninja-build clang rustc cargo python3 python3-matplotlib gdb strace")
LIBFUZZER_DOC = "https://llvm.org/docs/LibFuzzer.html#fuzzer-usage"


def run(argv: list[str], timeout: int = 15) -> dict[str, object]:
    try:
        result = subprocess.run(argv, capture_output=True, text=True,
                                timeout=timeout, check=False)
        return {"argv": argv, "exit_code": result.returncode,
                "stdout": result.stdout.strip(), "stderr": result.stderr.strip()}
    except (OSError, subprocess.TimeoutExpired) as exc:
        return {"argv": argv, "exit_code": None, "stdout": "", "stderr": str(exc)}


def version_tuple(text: str) -> tuple[int, ...] | None:
    match = re.search(r"\b(\d+)\.(\d+)(?:\.(\d+))?\b", text)
    return tuple(int(part or 0) for part in match.groups()) if match else None


def resolve_tool(name: str) -> tuple[str | None, str]:
    command = shutil.which(name)
    if command:
        return command, "PATH"
    # 非登入的 wsl.exe 程序不一定載入 ~/.cargo/env；僅為 Rust 工具補找標準位置。
    if name in {"rustc", "cargo"}:
        candidate = Path.home() / ".cargo" / "bin" / name
        if candidate.is_file() and os.access(candidate, os.X_OK):
            return str(candidate), "HOME/.cargo/bin fallback"
    return None, "not found"


def tool_info(name: str, required: bool, minimum: tuple[int, ...] | None = None,
              stable: bool = False) -> dict[str, object]:
    command, resolution = resolve_tool(name)
    info: dict[str, object] = {"required": required, "path": command,
                              "resolution": resolution,
                              "minimum_version": list(minimum) if minimum else None}
    if command is None:
        return {**info, "status": "FAIL" if required else "SKIPPED",
                "reason": "executable not found"}
    result = run([command, "--version"])
    output = str(result["stdout"] or result["stderr"])
    first_line = output.splitlines()[0] if output else ""
    parsed = version_tuple(first_line)
    valid = result["exit_code"] == 0 and (minimum is None or
            (parsed is not None and parsed >= minimum))
    if stable and not re.match(r"^rustc\s+\d+\.\d+\.\d+(?:\s|$)", first_line):
        valid = False
    return {**info, "status": "PASS" if valid else ("FAIL" if required else "SKIPPED"),
            "version": first_line, "parsed_version": list(parsed) if parsed else None,
            "stable_required": stable, "command": result,
            "reason": "version command and requirements satisfied" if valid else
                      "version command failed, version is too old, or stable toolchain is not active"}


def mem_available_bytes(text: str) -> int | None:
    match = re.search(r"^MemAvailable:\s+(\d+)\s+kB\s*$", text, re.MULTILINE)
    return int(match.group(1)) * 1024 if match else None


def unescape_mount(text: str) -> str:
    return re.sub(r"\\([0-7]{3})", lambda match: chr(int(match.group(1), 8)), text)


def containing_mount(path: Path, mountinfo: str) -> dict[str, str] | None:
    matches = []
    for line in mountinfo.splitlines():
        fields = line.split()
        if "-" not in fields or len(fields) < 7:
            continue
        separator = fields.index("-")
        if separator + 2 >= len(fields):
            continue
        mountpoint = Path(unescape_mount(fields[4]))
        if path == mountpoint or mountpoint in path.parents:
            matches.append({"mountpoint": str(mountpoint),
                            "filesystem": fields[separator + 1],
                            "source": unescape_mount(fields[separator + 2])})
    return max(matches, key=lambda item: len(item["mountpoint"])) if matches else None


def native_repo_path(path: Path, mount: dict[str, str] | None) -> bool:
    if not path.is_absolute() or re.match(r"^/mnt/[a-z](?:/|$)", str(path)):
        return False
    return mount is not None and mount["filesystem"] in NATIVE_FILESYSTEMS


def read_text(path: str) -> str:
    try:
        return Path(path).read_text(encoding="utf-8")
    except OSError:
        return ""


def libfuzzer_info(clang: dict[str, object]) -> dict[str, object]:
    if clang["status"] != "PASS":
        return {"required": False, "status": "SKIPPED", "reason": "clang is unavailable",
                "documentation": LIBFUZZER_DOC}
    # 僅編譯最小工具鏈探測，不建立 IPC 核心或執行 fuzz campaign。
    with tempfile.TemporaryDirectory(prefix="shm-ipc-fuzzer-probe-") as directory:
        source = Path(directory) / "probe.c"
        binary = Path(directory) / "probe"
        source.write_text("#include <stddef.h>\n#include <stdint.h>\n"
                          "int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {\n"
                          "  (void)data; (void)size; return 0;\n}\n", encoding="utf-8")
        result = run([str(clang["path"]), "-fsanitize=fuzzer", str(source), "-o", str(binary)])
    passed = result["exit_code"] == 0
    return {"required": False, "status": "PASS" if passed else "SKIPPED",
            "reason": "minimal target linked successfully" if passed else
                      "libFuzzer compile/link failed; fuzz scenarios must be skipped",
            "command": result, "documentation": LIBFUZZER_DOC}


def collect(repo_root: Path = REPO_ROOT) -> dict[str, object]:
    repo_root = repo_root.resolve()
    try:
        page_size = os.sysconf("SC_PAGE_SIZE")
    except (AttributeError, OSError, ValueError):
        page_size = None
    try:
        usable_cpus = len(os.sched_getaffinity(0))
    except (AttributeError, OSError):
        usable_cpus = os.cpu_count() or 0
    memory = mem_available_bytes(read_text("/proc/meminfo"))
    mount = containing_mount(repo_root, read_text("/proc/self/mountinfo"))
    checks = []

    def check(name: str, passed: bool, actual: object, expected: object) -> None:
        checks.append({"id": name, "required": True, "status": "PASS" if passed else "FAIL",
                       "actual": actual, "expected": expected})

    check("linux", platform.system() == "Linux", platform.system(), "Linux")
    check("architecture", platform.machine() == "x86_64", platform.machine(), "x86_64")
    check("byte_order", sys.byteorder == "little", sys.byteorder, "little")
    check("page_size", page_size == 4096, page_size, 4096)
    check("usable_cpus", usable_cpus >= 2, usable_cpus, ">= 2")
    check("available_memory", memory is not None and memory >= MIN_MEMORY_BYTES,
          memory, f">= {MIN_MEMORY_BYTES} bytes")
    check("repo_linux_filesystem", native_repo_path(repo_root, mount),
          {"path": str(repo_root), "mount": mount}, "native Linux filesystem, outside /mnt/<drive>")
    tools = {
        "gcc": tool_info("gcc", True, (12, 0, 0)),
        "g++": tool_info("g++", True, (12, 0, 0)),
        "cmake": tool_info("cmake", True, (3, 22, 0)),
        "rustc": tool_info("rustc", True, (1, 75, 0), stable=True),
        "cargo": tool_info("cargo", True),
    }
    python_ok = sys.version_info >= (3, 10)
    tools["python3"] = {"required": True, "status": "PASS" if python_ok else "FAIL",
                        "path": sys.executable, "version": platform.python_version(),
                        "minimum_version": [3, 10, 0], "resolution": "running interpreter"}
    optional = {name: tool_info(name, False) for name in ("clang", "ninja", "gdb", "strace")}
    optional["libfuzzer"] = libfuzzer_info(optional["clang"])
    matplotlib_available = importlib.util.find_spec("matplotlib") is not None
    optional["matplotlib"] = {"required": False,
                              "status": "PASS" if matplotlib_available else "SKIPPED",
                              "reason": "module found" if matplotlib_available else "module not found"}
    genmc = shutil.which("GenMC") or shutil.which("genmc")
    optional["genmc"] = {"required": False, "status": "NOT_CHECKED" if genmc else "SKIPPED",
                         "path": genmc, "reason": "Phase 12 compatibility is not checked in Phase 0"}
    failed = [entry["id"] for entry in checks if entry["status"] == "FAIL"]
    failed.extend(name for name, entry in tools.items() if entry["status"] == "FAIL")
    warnings = []
    if usable_cpus < 4:
        warnings.append("At least 4 usable CPUs are recommended; hiccup needs a third CPU.")
    return {"schema_version": 1, "generated_at_utc": datetime.now(timezone.utc).isoformat(),
            "status": "BLOCKED" if failed else "PASS", "failed_requirements": failed,
            "scope": "Phase 0 environment preflight; not engine capability verification",
            "host": {"kernel_release": platform.release(), "kernel_version": platform.version(),
                     "wsl_detected": "microsoft" in platform.release().lower(),
                     "os_release": read_text("/etc/os-release"), "logical_cpus": os.cpu_count()},
            "checks": checks, "tools": tools, "optional_tools": optional, "warnings": warnings,
            "limits": {"build_jobs_max": 4, "test_execution": "sequential by default",
                       "sessions_max": 2},
            "not_run": ["per-engine memfd/seals and cross-process mapping probes",
                        "per-engine lock-free atomic and shared futex probes",
                        "affinity and futex_waitv capability probes", "IPC tests and benchmarks",
                        "loom and GenMC model checks"],
            "installation_commands": [INSTALL_COMMAND] if failed else [],
            "installation_note": "Commands are suggestions only; this script never installs packages or runs sudo."}


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Check Phase 0 prerequisites without installing packages or running IPC tests.")
    parser.add_argument("--output", type=Path, default=REPO_ROOT / "reports" / "environment.json")
    args = parser.parse_args(argv)
    report = collect()
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(f"{report['status']} Phase 0 environment preflight")
    for entry in report["checks"]:
        print(f"{entry['status']} required {entry['id']}: {entry['actual']}")
    for name, entry in report["tools"].items():
        print(f"{entry['status']} required {name}: {entry.get('version', entry.get('reason'))}")
    for name, entry in report["optional_tools"].items():
        print(f"{entry['status']} optional {name}: {entry.get('version', entry.get('reason'))}")
    print(f"Report: {args.output.resolve()}")
    print("NOT_RUN engine capability probes, IPC tests, and benchmarks")
    for warning in report["warnings"]:
        print(f"WARNING {warning}")
    if report["failed_requirements"]:
        print("BLOCKED requirements: " + ", ".join(report["failed_requirements"]))
        print("Suggested package installation command (not executed):")
        print(INSTALL_COMMAND)
        print("For host, resource, filesystem, or version failures, fix the listed condition and rerun.")
    return 0 if report["status"] == "PASS" else 1


if __name__ == "__main__":
    raise SystemExit(main())
