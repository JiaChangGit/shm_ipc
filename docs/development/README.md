# 開發環境

開發、編譯、測試及量測都在 WSL 的 Linux 檔案系統執行。Windows 宿主可從 WSL 檔案系統編輯 repo；不要把 repo 放在 /mnt/c 執行 Gate。

## 環境檢查

    python3 -B scripts/probe_environment.py --output /tmp/shm-ipc-environment.json
    python3 -B scripts/ipc_pattern.py --selftest
    python3 -B -m unittest discover -s tests -v
    python3 -B scripts/check_workspace.py --output /tmp/shm-ipc-workspace.json

檢查報告寫到 `/tmp`，避免覆寫 repo 內追蹤的報告檔。

Phase 0 必要工具是 GCC/G++、CMake、Ninja、Python；版本與資源條件見 PLAN §3。Rust/Cargo 不阻擋主線。Clang/libFuzzer、gdb、strace 是按需工具。環境檢查不等於 C/C++ 的 memfd、atomic 或 futex capability probe，也不等於 Gate 通過。缺必要套件時，工具只列安裝指令，不會自行 sudo。

## 共用 AI 工具設定

專案規則共用 [AGENTS.md](../../AGENTS.md)，Claude Code 由 [CLAUDE.md](../../CLAUDE.md) 匯入。技能清單見 [SKILLS.md](../../SKILLS.md)；Codex／OpenCode 使用 .agents/skills/，Claude Code 使用 .claude/skills/。

框架工具由相鄰唯讀來源提供。.agf/ 保存本機來源路徑、manifest 與回復資料，不進版控；受管理技能副本也不追蹤。新 clone 可重建設定：

    python3 -B scripts/framework.py plan --source ../ai-general-framework
    python3 -B scripts/framework.py install --source ../ai-general-framework --apply
    python3 -B scripts/framework.py status

已有設定先用 update 預覽，再核對後加 --apply。不要手改受管理技能副本；框架會檢查 drift。新 clone 不配置框架也能執行 Phase 0 工具檢查。讀取相鄰框架來源的 Python 命令加 -B。宿主與 MCP 的範圍見 [hosts-and-mcp.md](hosts-and-mcp.md)。
