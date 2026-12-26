# 命令索引

命令從 repo 根目錄在 WSL／Linux 執行；Windows PowerShell 可用 python scripts/dev.py <命令> 進入 WSL。建置、測試和量測不要在 Windows 檔案系統執行。

## 通用檢查

檢查報告寫到 `/tmp`，避免覆寫 repo 內追蹤的報告檔。

| 用途 | 命令 |
|---|---|
| C／C++ 環境前置條件 | python3 -B scripts/probe_environment.py --output /tmp/shm-ipc-environment.json |
| 共用 pattern／histogram 向量 | python3 -B scripts/ipc_pattern.py --selftest |
| workspace 文件與設定 | python3 -B scripts/check_workspace.py --output /tmp/shm-ipc-workspace.json |
| Python regression | python3 -B -m unittest discover -s tests -v |
| 等待協定模型 | python3 -B model/check.py --all |

## 網頁

[網頁](https://jiachanggit.github.io/shm_ipc/)的每一步都是 `ipc-turns` 錄的。它開兩個真的程式共用一塊記憶體，照給的順序一次放行一步，走完印出記憶體的內容。改了 `c/tests/turns.c` 就要重錄。

| 用途 | 命令 |
|---|---|
| 建置 | python3 -B scripts/build_all.py --engine c --preset release |
| 走一種順序，K 是廚房，W 是外場 | build/c/release/ipc-turns sleep bare WKKW |
| 全部重錄 | python3 -B scripts/record_turns.py |
| 只比對，不改檔案 | python3 -B scripts/record_turns.py --check |
| 重錄[一步一步看](https://jiachanggit.github.io/shm_ipc/steps.html)的三章，要裝 strace | python3 -B scripts/record_steps.py |
| 只比對那三章，不改檔案 | python3 -B scripts/record_steps.py --check |
| 在自己的電腦上看，網址是 http://127.0.0.1:8000 | python3 -B -m http.server 8000 --bind 127.0.0.1 --directory web |

## 已完成 Gate 的重跑

    python3 -B scripts/build_all.py --engine c --preset release,asan,tsan
    python3 -B scripts/test_all.py --engine c --suite smoke,scenario,crash,stress
    python3 -B scripts/test_all.py --engine c --suite scenario,crash --preset asan
    python3 -B scripts/test_all.py --engine c --suite sweep
    python3 -B scripts/test_all.py --engine c --suite large,soak

    python3 -B scripts/build_all.py --engine cpp --preset release,asan,tsan
    python3 -B scripts/test_all.py --engine cpp --suite smoke,scenario,crash,stress
    python3 -B scripts/test_all.py --engine cpp --suite scenario,crash --preset asan
    python3 -B scripts/test_all.py --engine cpp --suite sweep
    python3 -B scripts/test_all.py --engine cpp --suite large,soak

    python3 -B scripts/test_all.py --suite interop

互通 suite 會跑 C／C++ 的四種有序配對，兩個 engine 的 Release 都要先建好；它不接受 --engine，也不和其他 suite 合併。單獨重跑一個方向可加 --case 'T040-c-cpp-*'。

    python3 -B scripts/bench_all.py --profile showcase
    python3 -B scripts/analyze_results.py

前者量測 24 次，約三分鐘，要三個以上的實體核心，期間不要跑其他重工作；後者由最新一批的原始結果產生 bench/report/。只想看自己的數字時，後者加 --output，避免蓋掉正式報告。原始碼和 commit 不同時，整批會判 FAIL。

以上是完整 Gate 指令，不代表目前工作樹剛重跑。狀態看 PROGRESS.md 與 reports/phase-*.json；timeout、完整案例集合和證據規則見 PLAN §0、§13–§15。

## 單獨的實驗

    build/c/release/ipc-double-fetch

對方在接上的過程中改寫容量和訊息最大長度，約 6 秒，要兩個以上的處理器核心。說明在 [double-fetch.md](docs/learning/double-fetch.md)。它也是 C 單元測試的一項；全部單元測試用 ctest --test-dir build/c/release -j4，約 7 秒。

    build/c/release/ipc-store-buffer

兩個執行緒各寫一個變數，再讀對方的，數兩邊都讀到舊值的次數，約 1 秒，要兩個以上的核心。說明在[第 1 章](docs/learning/phase-1.md)。

## 教材裡的圖

圖用 [D2](https://d2lang.com) 0.12.0 畫，`.d2` 是原稿，`.svg` 是畫好的。改了原稿就重畫，例如：

    d2 --scale 0.8 docs/learning/images/phase-5.d2 docs/learning/images/phase-5.svg

## 尚未實作

- --engine all 保留舊 C／C++／Rust 語義；Rust 尚未加入，該選項目前會 BLOCKED。主線 Gate 明列 --engine c 或 --engine cpp。

## 共享框架

ai-general-framework 是相鄰唯讀來源；只有需要時執行 python3 -B scripts/framework.py status。首次 clone 依開發環境文件配置。安裝或更新先預覽；不要改全域 AI 設定、登入資料或框架來源。
