# 開發進度

| Phase | 內容 | 狀態 | 驗證 commit | 報告 |
|---|---|---|---|---|
| 0 | 環境與骨架 | PASS | 442fb44 | [phase-0.json](reports/phase-0.json) |
| 1 | 等待協定模型 | PASS | 31d9f36 | [phase-1.json](reports/phase-1.json) |
| 2 | C 核心 | PASS | 83ac939 | [phase-2.json](reports/phase-2.json) |
| 3 | C 等待與通知 | PASS | 92b506f | [phase-3.json](reports/phase-3.json) |
| 4 | C Controller、worker、CLI | PASS | d765b92 | [phase-4.json](reports/phase-4.json) |
| 5 | Harness、C 驗證與規格凍結 | PASS | b3d675a | [phase-5.json](reports/phase-5.json) |
| 6 | C++20 獨立實作 | PASS | 3cf1e0f | [phase-6.json](reports/phase-6.json) |
| 7 | C／C++ 跨語言互通 | PASS | f70f8ad | [phase-7.json](reports/phase-7.json) |
| 8 | 聚焦 benchmark | PASS | f4d63f0 | [phase-8.json](reports/phase-8.json) |
| 9 | 展示與全新 clone 驗收 | PASS | f4565af | [phase-9.json](reports/phase-9.json) |

Phase 0–9 的 PASS 以各報告和驗證 commit 為準；Phase 6 的證據提交為 ca938ad，phase-6 tag 指向該證據。未開始的 Phase 不代表相關功能已存在。範圍調整與理由見 [D008](docs/deviations.md#d008主線聚焦-cc收斂後續範圍)；等待切片界線見 [D009](docs/deviations.md#d00950-ms-是等待請求上限不是排程保證)；互通另加的判定見 [D010](docs/deviations.md#d010互通另查兩端的-engine-與喚醒方式)。

2026-12-23 修正了 C 版接上檢查的一個錯誤，並重跑 C 的 Gate 與互通，見 [D012](docs/deviations.md#d012編譯器把接上時的欄位讀了兩次)。各 Phase 的報告是當時的紀錄，沒有改寫。

主線（Phase 0–9）已完成。選配工作見 [PLAN §17](docs/PLAN.md)，要先重新確認範圍才開始。
