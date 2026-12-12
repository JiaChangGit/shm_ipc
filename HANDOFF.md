# 開發交接

## 目標與規格

本專案是 x86-64 Linux user space 的 shared-memory SPSC IPC，目標是學習與展示 Linux 系統軟體／韌體能力。主線只做獨立的 C11、C++20 實作；Rust 是 Phase 9 後再評估的選配。

- 權威規格：[docs/PLAN.md](docs/PLAN.md)
- 進度與 Gate 報告：[PROGRESS.md](PROGRESS.md)
- 規格偏離：[docs/deviations.md](docs/deviations.md)
- 工作規則：[AGENTS.md](AGENTS.md)

不要讀完整 PLAN 或全部報告。先讀本檔與 PROGRESS，再讀 PLAN §0、§15 當前 Phase 及其「讀」欄指定章節；有問題才查相應章節與報告。

## 已完成

Phase 0–6 均有 Gate 報告及本地 commit/tag。C、C++ 核心與程序 runtime 已獨立完成，含 lease/copy、batch、poll/always/cond、正常排空、crash abort、syscall sweep、ASan/UBSan、TSan 與長時間案例。Gate 數字與限制以 reports/phase-5.json、reports/phase-6.json 為準；歷史失敗保留在報告中，不得改寫成通過。

## 下一步：Phase 7

目標：完成兩套既有 binary 的跨語言程序互通；不改核心演算法或 ABI。

開始前只讀：

- PLAN §0、§15 Phase 7
- PLAN §5、§8.8、§9.7、§10、§11.1–§11.2、§12.2、§13.3、§13.5–§13.6

矩陣固定為四個有序 Producer／Consumer 組合：C/C、C/C++、C++/C、C++/C++。Controller 使用 Producer 所屬 engine。每組跑 T003、T004、T017 batch 8、T021 Consumer crash；各跑 always 和 cond，共 32 案。test_all.py 目前拒絕 interop suite；Phase 7 要實作矩陣、保存每案結果並套用原 scenario 驗收，不可把尚未存在的 runner 當成功。

Gate 未過不得進 Phase 8。不可新增 Rust、MPMC、MCP server、benchmark 選項或其他核心功能。

## 工作邊界

- 在 WSL Linux repo 路徑執行。Windows 使用 python scripts/dev.py <命令>。
- 最多 -j4；測試循序；最多兩個 session。不要自行 sudo。
- 原始 v3 Markdown／HTML 僅作歷史來源；只改 docs/PLAN.md。
- ai-general-framework 唯讀。它的建議報告在 docs/framework/ai-general-framework-recommendations.md；本專案 session 不修改框架來源。
- Gate 證據列出命令、exit code、結果與未驗範圍；只接受完整矩陣 PASS。
