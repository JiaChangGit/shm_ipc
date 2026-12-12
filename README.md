# Shared-memory IPC engine

以 Linux user space 的跨程序通訊展示系統程式設計：有界 SPSC ring、共享原子欄位、futex 等待、程序啟動、正常排空與 crash abort。主線是兩份互不連結的 C11 與 C++20 實作。

## 目前進度

Phase 0–8 已完成。C 與 C++ 均支援 copy／lease、batch、poll／always／cond、Controller 與 worker、資源回收及故障注入。C++ 使用 move-only RAII 管理 fd 與 mapping，透過 std::atomic_ref 存取共享同步欄位，不連結 C 核心。

C 的驗證見 [Phase 5 報告](reports/phase-5.json)；C++ 的完整 Gate、原生測試與 Python 回歸見 [Phase 6 報告](reports/phase-6.json)。報告保留實際失敗、修正和重驗範圍。這些有限案例不能替代標準、排程或平台保證。

兩套實作也能互相通訊：C 與 C++ 的四種有序配對共 32 個互通案例全部通過，見 [Phase 7 報告](reports/phase-7.json)。在副本植入的三種配置錯誤，C++ 單獨測試都沒有發現，互通測試都抓得到；其中兩種原本會被 50 ms 的等待切片蓋住，因此另加了喚醒方式的判定（[D010](docs/deviations.md#d010互通另查兩端的-engine-與喚醒方式)）。

24 次固定 workload 的量測在 [效能觀察值](bench/report/report.md)，可由保存的原始結果逐位元組重生。64 bytes 的訊息，每次發布都喚醒對方時每秒約 200 萬筆，用 poll 約 1,500–1,600 萬筆；差距來自每筆一次、幾乎都叫不到人的 futex wake。數字只描述一台 WSL2 機器，不用來比較語言。

下一步是 Phase 9 面試展示文件與 fresh-clone 驗收。Rust 是選配，不是主線 Gate。

## 開始閱讀

- [開發交接](HANDOFF.md)：目前狀態與下一步。
- [開發環境](docs/development/README.md)：WSL 準備與可執行命令。
- [Phase 帶讀](docs/learning/README.md)：從模型、C 核心、等待協定讀到 C++ 資源所有權。
- [命令索引](SCRIPTS.md)、[技能索引](SKILLS.md)、[參考資料](REFERENCE.md)按需查閱。
- [框架使用紀錄與建議](docs/framework/README.md)：ai-general-framework 唯讀查核的經驗。

## 保證範圍

僅支援 x86-64 little-endian Linux；WSL2 benchmark 只供同一環境內比較。Crash 後不承諾訊息交付、不提供 exactly-once，也不修復舊 session。共享記憶體防禦範圍、模型涵蓋與未保證事項見 PLAN §6.5、§19.2。原生測試不是任意排程或弱記憶體序的完整證明。
