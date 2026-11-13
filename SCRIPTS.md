# 命令索引

以下命令在專案根目錄的 WSL/Linux 執行。Windows 宿主可在前面加 `python scripts/dev.py`；launcher 會進入目前 checkout 對應的 WSL 發行版，不經 shell 拼接參數。

| 目的 | 命令 | 產物或成功條件 |
|---|---|---|
| 環境檢查 | `python3 scripts/probe_environment.py` | `reports/environment.json`；必要條件全部成立才 exit 0 |
| 共用測試向量 | `python3 scripts/ipc_pattern.py --selftest` | payload、histogram、spin 自我檢查 |
| 腳本回歸 | `python3 -B -m unittest discover -s tests -v` | 有關錯誤輸入與邊界行為的檢查 |
| 設定與文件檢查 | `python3 -B scripts/check_workspace.py` | JSON/TOML、文件連結、技能副本與 Python 語法 |
| 準備三宿主技能 | `python3 -B scripts/framework.py install --apply` | 寫入本專案；已有配置時改用 update |
| 框架狀態 | `python3 -B scripts/framework.py status` | 核對來源可讀與受管理檔案 drift |
| 框架更新預覽 | `python3 -B scripts/framework.py update` | 只預覽；核對後加 `--apply` |
| 框架原生 CLI | `python3 -B scripts/framework.py cli -- --help` | 直接呼叫唯讀來源，禁止寫 bytecode |

Windows launcher 的回歸可在 PowerShell 執行 `python -B -m unittest discover -s tests -p test_launchers.py -v`，涵蓋完整 Windows→WSL 路徑的參數與退出碼。

例：從 Windows 的 PowerShell 檢查 Linux Rust 版本：

```powershell
python scripts/dev.py rustc --version
```

launcher 會把使用者的 `~/.cargo/bin` 放入子程序 PATH；不修改 shell 啟動檔。若 Windows 沒有 Python，也可直接使用：

```powershell
wsl.exe -d Ubuntu-26.04 --cd /home/user/src/shm_ipc --exec python3 -B scripts/dev.py rustc --version
```

`build_all.py`、`test_all.py`、`run_loom.py` 與 benchmark scripts 都是後續 Phase 的產物，目前沒有建立。PLAN 中的未來命令不能當作目前可執行的介面。
