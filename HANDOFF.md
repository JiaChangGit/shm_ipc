# 開發交接

## 目標與規格

本專案是 x86-64 Linux user space 的 shared-memory SPSC IPC，目標是學習與展示 Linux 系統軟體／韌體能力。主線只做獨立的 C11、C++20 實作；Rust 是 Phase 9 後再評估的選配。

- 權威規格：[docs/PLAN.md](docs/PLAN.md)
- 進度與 Gate 報告：[PROGRESS.md](PROGRESS.md)
- 規格偏離：[docs/deviations.md](docs/deviations.md)
- 工作規則：[AGENTS.md](AGENTS.md)

不要讀完整 PLAN 或全部報告。先讀本檔與 PROGRESS，再讀 PLAN §0、§15 當前 Phase 及其「讀」欄指定章節；有問題才查相應章節與報告。

## 已完成

Phase 0–8 均有 Gate 報告及本地 commit/tag。C、C++ 核心與程序 runtime 已獨立完成，含 lease/copy、batch、poll/always/cond、正常排空、crash abort、syscall sweep、ASan/UBSan、TSan 與長時間案例。Gate 數字與限制以 reports/phase-5.json、reports/phase-6.json 為準；歷史失敗保留在報告中，不得改寫成通過。

Phase 7 的互通 suite 由既有案例展開，另查兩端的 engine 與喚醒方式（D010）。報告出現「waits ended by the slice」時，先查兩邊的 epoch、waiters 位置，不要放寬門檻或重跑到通過。

## 下一步：Phase 9

目標：整理面試展示，並用全新的 clone 驗收。不改核心演算法、ABI 或既有判定。

開始前只讀：

- PLAN §0、§15 Phase 9、§19
- README、各階段報告的摘要與限制；設計細節按需讀 docs/learning/

要建立 docs/design-notes.md 與 docs/interview-guide.md，並整理 README 的 quick start。Gate 要在新 clone 依 README 建置、C 與 C++ 各過 smoke、跑完 32 案互通，再由 reports/phase-8/evidence/raw.tar.gz 重生量測報告並逐位元組比對。

不可重跑量測來換成比較好看的數字；要更新數字，就重做整個 Phase 8 的 Gate。

## 工作邊界

- 在 WSL Linux repo 路徑執行。Windows 使用 python scripts/dev.py <命令>。
- 最多 -j4；測試循序；最多兩個 session。不要自行 sudo。
- 原始 v3 Markdown／HTML 僅作歷史來源；只改 docs/PLAN.md。
- ai-general-framework 唯讀。它的建議報告在 docs/framework/ai-general-framework-recommendations.md；本專案 session 不修改框架來源。
- Gate 證據列出命令、exit code、結果與未驗範圍；只接受完整矩陣 PASS。
