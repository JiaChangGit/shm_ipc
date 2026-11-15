# 命令索引

完整批次若被外部工具中斷，可用 `--resume-from DIR --resume-source-hashes FILE --resume-validator-source FILE` 續跑。
三個參數必須一起提供，輸出目錄要另開；只沿用同一 checkout 中來源與判定未變、已完成且重驗通過的 PASS，
原本 FAIL 不會自動重試。報告分列沿用與新執行數量，細節見 [D005](docs/deviations.md#d005整批工具中斷後的測試續跑)。

以下命令在專案根目錄的 WSL/Linux 執行。Windows 宿主可在前面加 `python scripts/dev.py`；launcher 會進入目前 checkout 對應的 WSL 發行版，不經 shell 拼接參數。

| 目的 | 命令 | 產物或成功條件 |
|---|---|---|
| 環境檢查 | `python3 scripts/probe_environment.py` | `reports/environment.json`；必要條件全部成立才 exit 0 |
| 共用測試向量 | `python3 scripts/ipc_pattern.py --selftest` | payload、histogram、spin 自我檢查 |
| 等待協定模型 Gate | `python3 model/check.py --all` | 正確變體通過；錯誤變體產生反例；全部符合預期才 exit 0 |
| 保存模型結果 | `python3 model/check.py --all --output reports/phase-1-model.json` | 每個 case 的參數、實際結論、狀態數及反例 |
| C 建置 | `python3 scripts/build_all.py --engine c --preset release,asan,tsan` | 三個獨立 build 目錄；平行度最多 4 |
| C Release 單元測試 | `ctest --test-dir build/c/release --output-on-failure` | U1–U17，加上 wait_edges、state_wait、ctrl_runtime、worker_start、state_failure，共 22 項 |
| C ASan／UBSan | `ctest --test-dir build/c/asan --output-on-failure` | 同一組測試，含記憶體與未定義行為檢查 |
| C TSan | `ctest --test-dir build/c/tsan --output-on-failure -R '^U14$'` | 三模式各跑 copy 與 batch 8，每輪 100 萬筆；只驗單一程序雙執行緒 |
| C 跨程序等待 | `build/c/release/ipc-unit U15` | ALWAYS／COND 各 20 萬筆；5 秒切片，要求 late_ready=0 |
| C 等待邊界 | `build/c/release/ipc-wait-edges` | 控制 frame、signal、無資料喚醒、chaos 序列 |
| C 狀態通知 | `build/c/release/ipc-state-wait` | DRAINING／STOPPING／ABORTED、雙 epoch 與 waiter 清除 |
| C 控制 frame | `build/c/release/ipc-ctrl-runtime` | LE 編碼、錯誤長度、零長 packet、EOF 與 SIGPIPE 防護 |
| C START 狀態邊界 | `ctest --test-dir build/c/release -R '^worker_start$' --verbose` | 7 個固定時序案例；直接 fork 進 worker，實際 exec 由 run 驗證 |
| C 狀態通知失敗 | `build/c/release/ipc-state-failure` | 注入 wake 錯誤；兩端均嘗試通知，已發布狀態不回滾 |
| C 傳輸與排空 | `build/c/release/ipc-c run --messages 100000 --varlen --out-dir test-out/manual-copy` | RESULT OK；三個統計 JSON 與 live.json |
| C batch 與 COND | `build/c/release/ipc-c run --messages 100000 --varlen --batch 8 --notify cond --out-dir test-out/manual-batch` | 計數一致、verify 全 0；flushes 少於 count |
| C duration | `build/c/release/ipc-c run --duration-s 2 --warmup-s 0.5 --profile perf --out-dir test-out/manual-duration` | 分開記錄全部傳輸與 measure 區間 |
| C crash 與重建 | `build/c/release/ipc-c run --messages 100000 --sessions 3 --crash-at producer:AFTER_TAIL_PUBLISH:500 --out-dir test-out/manual-crash` | exit 2；第一個 ABORTED，其後兩個 OK |
| C 程序整合回歸 | `python3 -B -m unittest discover -s tests -p test_c_runtime.py -v` | 有限的正常、故障與資源回收案例；完整矩陣在 Phase 5 |
| C 竄改 Gate | `build/c/asan/ipc-c selftest corrupt --seed 1 --iters 200000` | attach 前／後交替竄改、合法 Status、buffer 邊界與有限步數 |
| C 能力探測 | `build/c/release/ipc-c probe --json` | 必要能力全部為 true；waitv 為選配 |
| 列出測試矩陣 | `python3 -B scripts/test_all.py --engine c --suite smoke,scenario,crash,stress --list` | 只列出選定案例，沒有執行 engine |
| 局部重跑 | `python3 -B scripts/test_all.py --engine c --suite scenario --case 'T009*'` | 選取符合 ID 或 scenario 的案例；報告 `complete_coverage=false` |
| Syscall 掃描 | `python3 -B scripts/sweep_syscalls.py --engine c` | ALWAYS／COND、三個 role 的 baseline 與 K+5 注入清單；可由 sweep suite 呼叫 |
| C fuzz 建置 | `python3 -B scripts/build_all.py --engine c --preset fuzz` | Clang coverage、ASan／UBSan 與 libFuzzer driver；完整流程見 [fuzz 說明](c/fuzz/README.md) |
| C++ 建置 | `python3 -B scripts/build_all.py --engine cpp --preset release,asan,tsan` | 獨立 C++20 核心與 runtime；不連結 C 版 |
| C++ Release 單元測試 | `ctest --test-dir build/cpp/release --output-on-failure` | U1–U17，加上 wait_edges、state_wait、control、worker_start、state_failure，共 22 項 |
| C++ ASan／UBSan | `ctest --test-dir build/cpp/asan --output-on-failure` | 同一組 22 項測試 |
| C++ TSan | `ctest --test-dir build/cpp/tsan --output-on-failure -R '^U14$'` | 同一虛擬位址的兩個 endpoint；三模式 × copy／batch 8，每輪 100 萬筆 |
| C++ 程序整合回歸 | `python3 -B -m unittest discover -s tests -p test_cpp_runtime.py -v` | 使用同一組 Python 判定，實際啟動 C++ binary |
| C++ 傳輸與排空 | `build/cpp/release/ipc-cpp run --messages 100000 --varlen --batch 8 --notify cond --out-dir test-out/manual-cpp` | 計數一致、verify 全 0；每個 role 各自輸出統計 |
| C++ 竄改 Gate | `build/cpp/asan/ipc-cpp selftest corrupt --seed 1 --iters 200000` | 不可信共享欄位與私有 buffer 的邊界檢查 |
| 腳本回歸 | `python3 -B -m unittest discover -s tests -v` | 有關錯誤輸入與邊界行為的檢查 |
| 設定與文件檢查 | `python3 -B scripts/check_workspace.py` | JSON/TOML、文件連結、技能副本與 Python 語法 |
| 準備三宿主技能 | `python3 -B scripts/framework.py install --apply` | 寫入本專案；已有配置時改用 update |
| 框架狀態 | `python3 -B scripts/framework.py status` | 核對來源可讀與受管理檔案 drift |
| 框架更新預覽 | `python3 -B scripts/framework.py update` | 只預覽；核對後加 `--apply` |
| 框架原生 CLI | `python3 -B scripts/framework.py cli -- --help` | 直接呼叫唯讀來源，禁止寫 bytecode |

Windows launcher 的回歸可在 PowerShell 執行 `python -B -m unittest discover -s tests -p test_launchers.py -v`，涵蓋完整 Windows→WSL 路徑的參數與退出碼。

Phase 5 的完整 Gate 在專案根目錄執行，測試循序進行，只有 T015 會同時啟動兩個 session：

```bash
python3 -B scripts/test_all.py --engine c --suite smoke,scenario,crash,stress
python3 -B scripts/test_all.py --engine c --suite scenario,crash --preset asan
python3 -B scripts/test_all.py --engine c --suite sweep
python3 -B scripts/test_all.py --engine c --suite large,soak
```

每次預設使用新的 `test-out/<engine>/<run-id>/`，保存各案 stdout／stderr、engine 統計、`case.json` 與整批 `report.json`。`test-out/` 不進 Git；正式驗收摘要與必要原始輸出另存 `reports/`。自行指定 `--output-dir` 時，目錄必須是新的或空的，避免覆蓋前次證據。`--case` 與 sweep 的 notify／role／target 篩選只適合局部除錯，不能當作完整 Gate。

T035 包含全部 50 個 chaos seeds 與兩種通知模式；T034 固定跑五分鐘並每十秒取樣。完整執行可能耗時較長，不以減少 seeds 或縮短時間代替規格。Large 因記憶體不足而略過時，報告必須保留 SKIPPED 與實際資源依據。

Phase 6 用同一份 harness 改驗 C++，不含 libFuzzer。四個批次均須完成；若外層工具也有執行上限，應在執行前依選定案例的 `timeout_seconds` 總和安排整批預算，不修改個別案例上限。

```bash
python3 -B scripts/test_all.py --engine cpp --suite smoke,scenario,crash,stress
python3 -B scripts/test_all.py --engine cpp --suite scenario,crash --preset asan
python3 -B scripts/test_all.py --engine cpp --suite sweep
python3 -B scripts/test_all.py --engine cpp --suite large,soak
```

預設每批循序執行。若手動並行，T015 本身會啟動兩個 session，執行期間不能再開另一個傳輸案例。原生 U14 的 TSan 結果只涵蓋單一程序的兩個執行緒；C++ 物件生命週期、lease 借用及跨程序 atomic 的限制見 [Phase 6 帶讀](docs/learning/phase-6.md)。

libFuzzer 的 120 秒 Gate 需要先建立 U13 corpus，再複製為可變動的工作目錄。以下路徑應未被前次實驗使用：

```bash
mkdir -p test-out/fuzz
build/c/fuzz/ipc-fuzz-corpus test-out/fuzz/initial-corpus
cp -a test-out/fuzz/initial-corpus test-out/fuzz/working-corpus
mkdir -p test-out/fuzz/artifacts
build/c/fuzz/ipc-fuzz-attach-recv test-out/fuzz/working-corpus -max_total_time=120 -max_len=5125 -seed=1 -timeout=5 -rss_limit_mb=1024 -artifact_prefix=test-out/fuzz/artifacts/ -print_final_stats=1
```

建置與驗收狀態不同；上面的命令可執行，不表示已通過本次 Gate。實際結果依 PROGRESS 與各階段報告判定。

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

`build_all.py` 已接受 c／cpp／rust／all 的建置要求，缺少 engine 來源或工具會明確回報 BLOCKED；目前已有 C 與 C++ 的實作。Rust sanitizer、跨語言 interop、`run_loom.py` 與 benchmark scripts 仍屬後續 Phase，不能因 CLI 已接受 engine 名稱就當作功能完成。
