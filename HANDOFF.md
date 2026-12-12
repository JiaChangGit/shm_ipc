# 開發交接

## 目標與規格

本專案是 x86-64 Linux user space 的 shared-memory SPSC IPC，目標是學習與展示 Linux 系統軟體／韌體能力。主線只做獨立的 C11、C++20 實作；Rust 是 Phase 9 後再評估的選配。

- 權威規格：[docs/PLAN.md](docs/PLAN.md)
- 進度與 Gate 報告：[PROGRESS.md](PROGRESS.md)
- 規格偏離：[docs/deviations.md](docs/deviations.md)
- 工作規則：[AGENTS.md](AGENTS.md)

不要讀完整 PLAN 或全部報告。先讀本檔與 PROGRESS，再讀 PLAN §0、§15 當前 Phase 及其「讀」欄指定章節；有問題才查相應章節與報告。

## 已完成

Phase 0–7 均有 Gate 報告及本地 commit/tag。C、C++ 核心與程序 runtime 已獨立完成，含 lease/copy、batch、poll/always/cond、正常排空、crash abort、syscall sweep、ASan/UBSan、TSan 與長時間案例。Gate 數字與限制以 reports/phase-5.json、reports/phase-6.json 為準；歷史失敗保留在報告中，不得改寫成通過。

Phase 7 的互通 suite 由既有案例展開，另查兩端的 engine 與喚醒方式（D010）。報告出現「waits ended by the slice」時，先查兩邊的 epoch、waiters 位置，不要放寬門檻或重跑到通過。

## 下一步：Phase 8

目標：固定 workload 的描述性量測，C 與 C++ 各四種 workload、每種 3 次，共 24 次。不改核心演算法或 ABI。

開始前只讀：

- PLAN §0、§15 Phase 8
- PLAN §9.5–§9.7、§10、§13 的結果驗收規則、§14

要建立 scripts/bench_all.py 與 scripts/analyze_results.py；bench/results/ 不進版控，bench/report/ 的報告要能由原始結果重生。數字只描述這台機器，不做顯著性或「哪個語言較快」的結論。

Gate 未過不得進 Phase 9。不可新增 Rust、MPMC、MCP server、其他 workload 或核心功能。

## 工作邊界

- 在 WSL Linux repo 路徑執行。Windows 使用 python scripts/dev.py <命令>。
- 最多 -j4；測試循序；最多兩個 session。不要自行 sudo。
- 原始 v3 Markdown／HTML 僅作歷史來源；只改 docs/PLAN.md。
- ai-general-framework 唯讀。它的建議報告在 docs/framework/ai-general-framework-recommendations.md；本專案 session 不修改框架來源。
- Gate 證據列出命令、exit code、結果與未驗範圍；只接受完整矩陣 PASS。
