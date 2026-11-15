# 開發進度

| Phase | 內容 | 狀態 | commit | 報告 |
|---|---|---|---|---|
| 0 | 環境與骨架 | PASS | 442fb44 | [phase-0.json](reports/phase-0.json) |
| 1 | 等待協定模型 | PASS | 31d9f36 | [phase-1.json](reports/phase-1.json) |
| 2 | C 核心 | PASS | 83ac939 | [phase-2.json](reports/phase-2.json) |
| 3 | C 等待與通知 | PASS | 92b506f | [phase-3.json](reports/phase-3.json) |
| 4 | C Controller、worker、CLI | PASS | d765b92 | [phase-4.json](reports/phase-4.json) |
| 5 | Harness、C 驗證與規格凍結 | PASS | b3d675a | [phase-5.json](reports/phase-5.json) |
| 6 | C++20 獨立實作 | PASS | 3cf1e0f | [phase-6.json](reports/phase-6.json) |
| 7 | Rust 獨立實作與 loom | NOT_STARTED | — | — |
| 8 | 跨語言互通 | NOT_STARTED | — | — |
| 9 | Benchmark 與報告 | NOT_STARTED | — | — |
| 10 | C 效能實驗 | NOT_STARTED | — | — |
| 11 | C 多 worker 拓樸 | NOT_STARTED | — | — |
| 12 | GenMC（選配） | NOT_STARTED | — | — |
| 13 | 收尾 | NOT_STARTED | — | — |

狀態以實際 Gate 證據為準。commit 欄記錄受驗證的實作版本；各 `phase-N` tag 指向其後包含報告與進度的證據提交，避免報告內含自身提交雜湊。尚未開始的 Phase 不代表其中的程式或命令已存在。
