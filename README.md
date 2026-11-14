# Shared-memory IPC engine

這個專案從 Linux user space 的跨程序通訊出發，研究有界 SPSC ring、記憶體順序、futex 等待與行程生命週期。C11、C++20、Rust 各自實作同一份協定，再以共同測試和量測方法比較。

目前完成 Phase 0–4：C 版可由 Controller 啟動兩個獨立 worker，透過 sealed memfd 傳遞資料，支援 copy／lease、batch、三種通知模式、正常排空、crash abort 與連續 session。Phase 4 四條 Gate 的退出碼為 0、0、0、2；Release、ASan／UBSan 各 22 項測試與 35 項 Python 測試通過，TSan 依規格僅驗證雙執行緒 queue。完整證據見 [Phase 4 報告](reports/phase-4.json)；完整 scenario／syscall 掃描與 C++／Rust 尚在後續階段。

## 從這裡開始

1. 依 [開發環境](docs/development/README.md) 檢查 WSL 與工具。
2. 依序閱讀 [Phase 0](docs/learning/phase-0.md) 的環境與向量、[Phase 1](docs/learning/phase-1.md) 的反例、[Phase 2](docs/learning/phase-2.md) 的 C 核心、[Phase 3](docs/learning/phase-3.md) 的等待協定，以及 [Phase 4](docs/learning/phase-4.md) 的程序生命週期。
3. 需要接續開發時，從 [AGENTS.md](AGENTS.md) 與目前 Phase 的規格開始。

[命令索引](SCRIPTS.md)、[技能索引](SKILLS.md)、[參考資料](REFERENCE.md)各自列出需要時才讀取的入口。開發過程中對協作工具的觀察記在[框架實驗紀錄](docs/framework/README.md)。

## 保證範圍

設計僅支援 x86-64 little-endian Linux；WSL2 量測用於同一環境內的相對比較。Crash 後不承諾訊息交付、不提供 exactly-once，也不修復舊 session。對不可信對端的保證、模型涵蓋範圍，以及 lock-free 與阻塞介面的差別，詳見 PLAN §6.5、§20。原生測試不等於任意排程或弱記憶體序的完整證明；Phase 4 的有限 crash 案例也不能替代 Phase 5 的完整掃描。
