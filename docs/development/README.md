# 開發環境

專案在 WSL2 的 x86-64 Linux 執行，repo 放在 Linux 檔案系統。Windows 的 Codex 可以透過 `\\wsl.localhost\Ubuntu-26.04\home\user\src\shm_ipc` 編輯檔案；編譯、測試與量測仍在 WSL 執行。

## 第一次檢查

在專案根目錄執行：

```bash
python3 -B scripts/dev.py python3 scripts/probe_environment.py
python3 -B scripts/ipc_pattern.py --selftest
python3 -B -m unittest discover -s tests -v
python3 -B scripts/check_workspace.py
```

第一個命令會補上使用者 Rust 工具目錄，再檢查 PLAN §3.1。直接執行 probe 也會辨識常見的 Rust 安裝位置，報告會指出工具從哪裡找到。必要條件不足就回傳非零；先處理原因，不把後續能力測試標為通過。

GCC/G++、CMake、Python、stable Rust/cargo 與主機資源是 Phase 0 的必要檢查。Clang/libFuzzer 可依規格缺省並標示後續 fuzz 尚不可用。`memfd`、跨程序 atomic、shared futex、affinity 與 `futex_waitv` 的實際能力由各語言的 probe 驗證；版本檢查不能代替它們。C 的 probe 已在 Phase 2 建立，其他語言仍待各自的實作階段。

C 核心與等待的建置、驗收命令見 [Phase 2](../learning/phase-2.md)、[Phase 3](../learning/phase-3.md)及[命令索引](../../SCRIPTS.md)。尚未建置 C 執行檔時，Python suite 會略過 `test_c_cli.py`，這不代表 C 的 Gate 通過；正式驗收必須先完成三個 preset 的建置。TSan 依 PLAN §11.4 只跑 U14 的雙執行緒 queue，跨程序 U15 由 Release 與 ASan 驗證。

缺必要套件時，probe 會列出指令供處理。本專案不自行使用 sudo，也不新增容器或更動全域工具設定。

## 共用 AI 工具設定

三個宿主的專案規則共用 [AGENTS.md](../../AGENTS.md)，Claude 由 [CLAUDE.md](../../CLAUDE.md) 匯入。技能、設定、MCP 與驗證限制見 [hosts-and-mcp.md](hosts-and-mcp.md)。

框架採 `shared` 模式；技能與按需指引複製到專案，Python helpers 從唯讀的來源執行。預設尋找相鄰的 `ai-general-framework`，也可用 `--source` 指定其他 checkout：

```bash
python3 -B scripts/framework.py plan --source ../ai-general-framework
python3 -B scripts/framework.py install --source ../ai-general-framework --apply
python3 -B scripts/framework.py status
```

已有配置時以 `update` 預覽，再加 `--apply`。不要手改受管理的技能副本；工具會檢查本地 drift。`AGENTS.md`、`CLAUDE.md` 和原生宿主設定由本專案維護，框架保留它們。

Windows 宿主請透過 `python scripts/dev.py python3 -B scripts/framework.py status` 進入 WSL，避免讓 Windows Python 解讀 Linux manifest 路徑。這份 checkout 的 `.agf/` 是 WSL 配置；要改為原生 Windows 工作環境，另以該環境配置並核對路徑。

`.agf/` 包含絕對路徑、來源版本、配置 manifest、備份及本機紀錄，因此不進版控；由它管理的 `.agents/skills/`、`.claude/skills/` 也不追蹤，透過 install 重建。不要只追蹤技能副本卻排除 manifest，否則新 clone 的安裝器會將副本判為非受管理的檔案並停止。全新 clone 若不使用 AI 框架，Phase 0 的環境檢查與向量腳本仍可獨立執行；要使用共享 helpers，先執行上面的 install。配置的技能保留[來源 MIT 授權](../framework/AGF-LICENSE.txt)。

## 目前與後續階段

Phase 0 只建立骨架、共用向量、環境與工作入口；不建立空的 C/C++/Rust build targets。需要的語言目錄、測試及實驗由各 Phase 產生，以免空檔讓人誤以為已有可建置核心。命令索引見 [SCRIPTS.md](../../SCRIPTS.md)，詳細帶讀見 [learning/](../learning/README.md)。
