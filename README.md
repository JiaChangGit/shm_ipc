# Shared-memory IPC engine

以 Linux user space 的跨程序通訊展示系統程式設計：有界 SPSC ring、共享原子欄位、futex 等待、程序啟動、正常排空與 crash abort。主線是兩份互不連結的 C11 與 C++20 實作。

## 目前進度

Phase 0–6 已完成。C 與 C++ 均支援 copy／lease、batch、poll／always／cond、Controller 與 worker、資源回收及故障注入。C++ 使用 move-only RAII 管理 fd 與 mapping，透過 std::atomic_ref 存取共享同步欄位，不連結 C 核心。

C 的驗證見 [Phase 5 報告](reports/phase-5.json)；C++ 的完整 Gate、原生測試與 Python 回歸見 [Phase 6 報告](reports/phase-6.json)。報告保留實際失敗、修正和重驗範圍。這些有限案例不能替代標準、排程或平台保證。

下一步是 Phase 7 C／C++ 跨語言互通、Phase 8 固定 workload 的描述性量測，以及 Phase 9 面試展示文件與 fresh-clone 驗收。Rust 是選配，不是主線 Gate。

## 開始閱讀

- [開發交接](HANDOFF.md)：目前狀態與下一步。
- [開發環境](docs/development/README.md)：WSL 準備與可執行命令。
- [Phase 帶讀](docs/learning/README.md)：從模型、C 核心、等待協定讀到 C++ 資源所有權。
- [命令索引](SCRIPTS.md)、[技能索引](SKILLS.md)、[參考資料](REFERENCE.md)按需查閱。
- [框架使用紀錄與建議](docs/framework/README.md)：ai-general-framework 唯讀查核的經驗。

## 保證範圍

僅支援 x86-64 little-endian Linux；WSL2 benchmark 只供同一環境內比較。Crash 後不承諾訊息交付、不提供 exactly-once，也不修復舊 session。共享記憶體防禦範圍、模型涵蓋與未保證事項見 PLAN §6.5、§19.2。原生測試不是任意排程或弱記憶體序的完整證明。
