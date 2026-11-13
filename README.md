# Shared-memory IPC engine

這個專案從 Linux user space 的跨程序通訊出發，研究有界 SPSC ring、記憶體順序、futex 等待與行程生命週期。C11、C++20、Rust 各自實作同一份協定，再以共同測試和量測方法比較。

Phase 0 與 Phase 1 已通過：環境、共用向量及等待協定模型已就緒。模型的 25 組案例包含 12 組正向窮舉與 13 組預期失敗的反例，詳見 [Phase 1 報告](reports/phase-1.json)。資料傳輸核心尚未實作；完整設計與後續驗收見 [PLAN](docs/PLAN.md)，各階段狀態見 [PROGRESS](PROGRESS.md)。

## 從這裡開始

1. 依 [開發環境](docs/development/README.md) 檢查 WSL 與工具。
2. 從 [Phase 0 帶讀](docs/learning/phase-0.md) 看環境與共用向量，再讀 [Phase 1](docs/learning/phase-1.md) 的模型與真實反例。
3. 需要接續開發時，從 [AGENTS.md](AGENTS.md) 與目前 Phase 的規格開始。

[命令索引](SCRIPTS.md)、[技能索引](SKILLS.md)、[參考資料](REFERENCE.md)各自列出需要時才讀取的入口。開發過程中對協作工具的觀察記在[框架實驗紀錄](docs/framework/README.md)。

## 保證範圍

設計僅支援 x86-64 little-endian Linux；WSL2 量測用於同一環境內的相對比較。Crash 後不承諾訊息交付、不提供 exactly-once，也不修復舊 session。對不可信對端的保證、模型檢查涵蓋範圍，以及 lock-free 與阻塞介面的差別，詳見 PLAN §6.5、§20。這些是設計界線，目前尚未由核心實作驗證。
