# Shared-memory IPC engine

這個專案從 Linux user space 的跨程序通訊出發，研究有界 SPSC ring、記憶體順序、futex 等待與行程生命週期。C11、C++20、Rust 各自實作同一份協定，再以共同測試和量測方法比較。

目前通過 Phase 0–2：環境、等待協定模型，以及 C 的共享記憶體與 SPSC 核心已就緒。C 核心具備 sealed memfd／呼叫端記憶體、lease／staging、copy API 與防禦檢查；驗收包含 Release、ASan／UBSan、TSan、20 萬輪竄改與跨程序能力探測，詳見 [Phase 2 報告](reports/phase-2.json)。等待／通知、Controller 與 C++／Rust 實作仍在後續階段。

## 從這裡開始

1. 依 [開發環境](docs/development/README.md) 檢查 WSL 與工具。
2. 從 [Phase 0](docs/learning/phase-0.md) 看環境與向量，再讀 [Phase 1](docs/learning/phase-1.md) 的反例及 [Phase 2](docs/learning/phase-2.md) 的 C 程式帶讀。
3. 需要接續開發時，從 [AGENTS.md](AGENTS.md) 與目前 Phase 的規格開始。

[命令索引](SCRIPTS.md)、[技能索引](SKILLS.md)、[參考資料](REFERENCE.md)各自列出需要時才讀取的入口。開發過程中對協作工具的觀察記在[框架實驗紀錄](docs/framework/README.md)。

## 保證範圍

設計僅支援 x86-64 little-endian Linux；WSL2 量測用於同一環境內的相對比較。Crash 後不承諾訊息交付、不提供 exactly-once，也不修復舊 session。對不可信對端的保證、模型涵蓋範圍，以及 lock-free 與阻塞介面的差別，詳見 PLAN §6.5、§20。目前的 C 核心驗收不包含完整 crash 生命週期、阻塞等待與跨語言互通，不能由這一階段的通過結果推論那些功能已完成。
