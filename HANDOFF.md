# 開發交接

## 目標與規格

本專案是 x86-64 Linux user space 的 shared-memory SPSC IPC，目標是學習與展示 Linux 系統軟體／韌體能力。主線只做獨立的 C11、C++20 實作；Rust 是 Phase 9 後再評估的選配。

- 權威規格：[docs/PLAN.md](docs/PLAN.md)
- 進度與 Gate 報告：[PROGRESS.md](PROGRESS.md)
- 規格偏離：[docs/deviations.md](docs/deviations.md)
- 工作規則：[AGENTS.md](AGENTS.md)

不要讀完整 PLAN 或全部報告。先讀本檔與 PROGRESS，再讀 PLAN §0、§15 當前 Phase 及其「讀」欄指定章節；有問題才查相應章節與報告。

## 已完成

Phase 0–9 均有 Gate 報告及本地 commit/tag。C、C++ 核心與程序 runtime 已獨立完成，含 lease/copy、batch、poll/always/cond、正常排空、crash abort、syscall sweep、ASan/UBSan、TSan 與長時間案例。Gate 數字與限制以 reports/phase-5.json、reports/phase-6.json 為準；歷史失敗保留在報告中，不得改寫成通過。

Phase 7 的互通 suite 由既有案例展開，另查兩端的 engine 與喚醒方式（D010）。報告出現「waits ended by the slice」時，先查兩邊的 epoch、waiters 位置，不要放寬門檻或重跑到通過。

C 版讀共享欄位要經過 `volatile`（或 atomic），C++ 版要經過 `atomic_ref`。新增這類讀取時，除了看程式碼，也要看編出來的指令讀了幾次（D012）。

`web/` 是教學網頁，資料由 `scripts/record_turns.py` 跑 `ipc-turns` 錄成。改 `c/tests/turns.c` 要重錄，`tests/test_turns.py` 會比對。`web/steps.html` 是教材第 1、2、4 章，資料由 `scripts/record_steps.py` 錄，改 `model/`、`c/tests/steps.c` 或啟動和結束的流程就要重錄，`tests/test_steps.py` 會比對。推到 main 後由 `.github/workflows/pages.yml` 公開。

## 下一步

主線已經完成，沒有排定的階段。接手時先做這兩件事，確認狀態和這裡寫的一致：

- `git status -sb` 與 `git log --oneline -1`
- 照 README「快速開始」跑一遍；三個測試命令應是 12、12、32 個案例通過

之後若要改動：

- 改 engine、ABI 或等待協定：兩套都要改，重跑受影響 Phase 的 Gate，再跑 32 案互通。
- 改 README 或教材裡的命令：在全新的 clone 把那一段實際跑過。
- 更新效能數字：重做整個 Phase 8 的 Gate，不可只補跑某幾次。
- Rust、其他 workload、與 pipe 比較等選配：先和使用者確認範圍與驗收方式（PLAN §17）。

## 工作邊界

- 在 WSL Linux repo 路徑執行。Windows 使用 python scripts/dev.py <命令>。
- 最多 -j4；測試循序；最多兩個 session。不要自行 sudo。
- 原始 v3 Markdown／HTML 僅作歷史來源；只改 docs/PLAN.md。
- ai-general-framework 唯讀。它的建議報告在 docs/framework/ai-general-framework-recommendations.md；本專案 session 不修改框架來源。
- Gate 證據列出命令、exit code、結果與未驗範圍；只接受完整矩陣 PASS。
