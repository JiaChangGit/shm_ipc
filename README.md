# Shared-memory IPC engine

這個專案從 Linux user space 的跨程序通訊出發，研究有界 SPSC ring、記憶體順序、futex 等待與行程生命週期。C11、C++20、Rust 各自實作同一份協定，再以共同測試和量測方法比較。

目前通過 Phase 0–3：環境、協定模型與 C 的共享記憶體核心已就緒，C library 也提供三種等待模式、deadline、自動 flush、spin 與通知。Release、ASan／UBSan 各 19 項測試通過，TSan 驗證三模式雙執行緒；跨程序測試的 5 秒切片下，兩種 futex 模式皆為 late_ready=0，詳見 [Phase 3 報告](reports/phase-3.json)。Controller、run／worker CLI 與 C++／Rust 實作仍在後續階段。

## 從這裡開始

1. 依 [開發環境](docs/development/README.md) 檢查 WSL 與工具。
2. 依序閱讀 [Phase 0](docs/learning/phase-0.md) 的環境與向量、[Phase 1](docs/learning/phase-1.md) 的反例、[Phase 2](docs/learning/phase-2.md) 的 C 核心，以及 [Phase 3](docs/learning/phase-3.md) 的等待協定。
3. 需要接續開發時，從 [AGENTS.md](AGENTS.md) 與目前 Phase 的規格開始。

[命令索引](SCRIPTS.md)、[技能索引](SKILLS.md)、[參考資料](REFERENCE.md)各自列出需要時才讀取的入口。開發過程中對協作工具的觀察記在[框架實驗紀錄](docs/framework/README.md)。

## 保證範圍

設計僅支援 x86-64 little-endian Linux；WSL2 量測用於同一環境內的相對比較。Crash 後不承諾訊息交付、不提供 exactly-once，也不修復舊 session。對不可信對端的保證、模型涵蓋範圍，以及 lock-free 與阻塞介面的差別，詳見 PLAN §6.5、§20。原生等待測試不等於任意排程或弱記憶體序的完整證明；完整 crash 生命週期與跨語言互通仍待後續驗收。
