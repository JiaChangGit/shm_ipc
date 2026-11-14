# 命令索引

以下命令在專案根目錄的 WSL/Linux 執行。Windows 宿主可在前面加 `python scripts/dev.py`；launcher 會進入目前 checkout 對應的 WSL 發行版，不經 shell 拼接參數。

| 目的 | 命令 | 產物或成功條件 |
|---|---|---|
| 環境檢查 | `python3 scripts/probe_environment.py` | `reports/environment.json`；必要條件全部成立才 exit 0 |
| 共用測試向量 | `python3 scripts/ipc_pattern.py --selftest` | payload、histogram、spin 自我檢查 |
| 等待協定模型 Gate | `python3 model/check.py --all` | 正確變體通過；錯誤變體產生反例；全部符合預期才 exit 0 |
| 保存模型結果 | `python3 model/check.py --all --output reports/phase-1-model.json` | 每個 case 的參數、實際結論、狀態數及反例 |
| C 建置 | `python3 scripts/build_all.py --engine c --preset release,asan,tsan` | 三個獨立 build 目錄；平行度最多 4 |
| C Release 單元測試 | `ctest --test-dir build/c/release --output-on-failure` | U1–U17，加上 wait_edges、state_wait，共 19 項 |
| C ASan／UBSan | `ctest --test-dir build/c/asan --output-on-failure` | 同一組測試，含記憶體與未定義行為檢查 |
| C TSan | `ctest --test-dir build/c/tsan --output-on-failure -R '^U14$'` | 三模式各跑 copy 與 batch 8，每輪 100 萬筆；只驗單一程序雙執行緒 |
| C 跨程序等待 | `build/c/release/ipc-unit U15` | ALWAYS／COND 各 20 萬筆；5 秒切片，要求 late_ready=0 |
| C 等待邊界 | `build/c/release/ipc-wait-edges` | 控制 frame、signal、無資料喚醒、chaos 序列 |
| C 狀態通知 | `build/c/release/ipc-state-wait` | DRAINING／STOPPING／ABORTED、雙 epoch 與 waiter 清除 |
| C 竄改 Gate | `build/c/asan/ipc-c selftest corrupt --seed 1 --iters 200000` | attach 前／後交替竄改、合法 Status、buffer 邊界與有限步數 |
| C 能力探測 | `build/c/release/ipc-c probe --json` | 必要能力全部為 true；waitv 為選配 |
| 腳本回歸 | `python3 -B -m unittest discover -s tests -v` | 有關錯誤輸入與邊界行為的檢查 |
| 設定與文件檢查 | `python3 -B scripts/check_workspace.py` | JSON/TOML、文件連結、技能副本與 Python 語法 |
| 準備三宿主技能 | `python3 -B scripts/framework.py install --apply` | 寫入本專案；已有配置時改用 update |
| 框架狀態 | `python3 -B scripts/framework.py status` | 核對來源可讀與受管理檔案 drift |
| 框架更新預覽 | `python3 -B scripts/framework.py update` | 只預覽；核對後加 `--apply` |
| 框架原生 CLI | `python3 -B scripts/framework.py cli -- --help` | 直接呼叫唯讀來源，禁止寫 bytecode |

Windows launcher 的回歸可在 PowerShell 執行 `python -B -m unittest discover -s tests -p test_launchers.py -v`，涵蓋完整 Windows→WSL 路徑的參數與退出碼。

單獨查看普通 store 在 TSO 下的反例：

```bash
python3 model/check.py --variant cond_plain_store --memory-model TSO --capacity 1 --messages 2 --batch 1
```

輸出中的 `FAIL` 是該協定變體被找到錯誤；若這正是規格要求的結果，命令仍可 exit 0。模型的用途與界線見 [model/README.md](model/README.md)。

例：從 Windows 的 PowerShell 檢查 Linux Rust 版本：

```powershell
python scripts/dev.py rustc --version
```

launcher 會把使用者的 `~/.cargo/bin` 放入子程序 PATH；不修改 shell 啟動檔。若 Windows 沒有 Python，也可直接使用：

```powershell
wsl.exe -d Ubuntu-26.04 --cd /home/user/src/shm_ipc --exec python3 -B scripts/dev.py rustc --version
```

`build_all.py` 目前只支援 C。`test_all.py`、`run_loom.py` 與 benchmark scripts 是後續 Phase 的產物，尚未建立。PLAN 中的未來命令不能當作目前可執行的介面。
