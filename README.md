# Shared-memory IPC engine

這個專案從 Linux user space 的跨程序通訊出發，研究有界 SPSC ring、記憶體順序、futex 等待與行程生命週期。C11、C++20、Rust 各自實作同一份協定，再以共同測試和量測方法比較。

目前完成 Phase 0–6：C11 與 C++20 各自實作核心、Controller 與 worker，支援 copy／lease、batch、三種通知模式、排空與 crash abort。C++ 以 move-only owner 管理 fd 與 mapping，透過 `std::atomic_ref` 存取共享同步欄位，不連結 C 版核心。Rust、跨語言互通與正式 benchmark 留在後續階段。

C 的驗證見 [Phase 5 報告](reports/phase-5.json)，包含 100 組 chaos、1,019 個 syscall 注入點與 120 秒 fuzz。C++ 的四個完整 Gate 共通過 285 個案例，其中包含 100 組 chaos、859 個 syscall 注入點、最大映射與 300 秒 soak，另有原生測試、TSan 與 110 項 Python 回歸，詳見 [Phase 6 報告](reports/phase-6.json)。這些是有限案例的證據，不能取代保證範圍的說明。

早期失敗與中斷也保留在報告中：C 批次曾依 [D005](docs/deviations.md#d005整批工具中斷後的測試續跑) 續跑；C++ 修正了 [D007](docs/deviations.md#d007soak-取樣不跨越執行截止) 的 soak 取樣邊界，另保存 `late_ready` 失敗與 WSL 記憶體耗盡時的不完整輸出，環境恢復後重新執行完整 Gate。

## 從這裡開始

1. 依 [開發環境](docs/development/README.md) 檢查 WSL 與工具。
2. 依序閱讀 [Phase 0](docs/learning/phase-0.md) 的環境與向量、[Phase 1](docs/learning/phase-1.md) 的反例、[Phase 2](docs/learning/phase-2.md) 的 C 核心、[Phase 3](docs/learning/phase-3.md) 的等待協定、[Phase 4](docs/learning/phase-4.md) 的程序生命週期、[Phase 5](docs/learning/phase-5.md) 的測試與證據判定，以及 [Phase 6](docs/learning/phase-6.md) 的 C++ 資源歸屬與共享協定。
3. 需要接續開發時，從 [AGENTS.md](AGENTS.md) 與目前 Phase 的規格開始。

[命令索引](SCRIPTS.md)、[技能索引](SKILLS.md)、[參考資料](REFERENCE.md)各自列出需要時才讀取的入口。開發過程中對協作工具的觀察記在[框架實驗紀錄](docs/framework/README.md)。

## 保證範圍

設計僅支援 x86-64 little-endian Linux；WSL2 量測用於同一環境內的相對比較。Crash 後不承諾訊息交付、不提供 exactly-once，也不修復舊 session。對不可信對端的保證、模型涵蓋範圍，以及 lock-free 與阻塞介面的差別，詳見 PLAN §6.5、§20。原生測試不等於任意排程或弱記憶體序的完整證明；Phase 4 的有限 crash 案例也不能替代 Phase 5 的完整掃描。
