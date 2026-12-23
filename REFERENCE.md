# 參考資料

## 專案主線

- [設計說明](docs/design-notes.md)：全貌、取捨與界線。
- [開發交接](HANDOFF.md)：目前狀態。
- [PLAN](docs/PLAN.md)：唯一有效規格。原始 v3 Markdown 與舊 HTML 只作歷史來源。
- [PROGRESS](PROGRESS.md)：Phase 0–9 實際狀態及報告。
- [Phase 1 模型](model/README.md)：SC／TSO 簡化模型與反例界線。
- [C 核心介面](c/include/ipc.h)、[Phase 2 帶讀](docs/learning/phase-2.md)：ABI、資源所有權、lease 與 copy API。
- [Phase 3 帶讀](docs/learning/phase-3.md)：等待、通知、deadline 與測試證據界線。
- [Phase 4 帶讀](docs/learning/phase-4.md)：Controller、worker、啟動與回收。
- [Phase 5 帶讀](docs/learning/phase-5.md)：測試矩陣、syscall 注入與報告驗收。
- [Phase 6 帶讀](docs/learning/phase-6.md)：atomic_ref、物件生命週期與 C++ RAII。
- [Phase 7 帶讀](docs/learning/phase-7.md)：跨語言互通、配置錯誤與被切片蓋住的喚醒。
- [Phase 8 帶讀](docs/learning/phase-8.md)、[效能觀察值](bench/report/report.md)：固定 workload、有效樣本的條件與數字的界線。
- [C Gate](reports/phase-5.json)、[C++ Gate](reports/phase-6.json)、[互通 Gate](reports/phase-7.json)：實際結果與限制。
- [框架觀察](docs/framework/README.md)：不把單一專案限制擴充成通用規則。

## 外部技術資料

| 主題 | 來源 | 使用方式 |
|---|---|---|
| memfd 與 seals | [memfd_create(2)](https://man7.org/linux/man-pages/man2/memfd_create.2.html) | 核對 flags、seals 與失敗條件 |
| futex | [futex(2)](https://man7.org/linux/man-pages/man2/futex.2.html) | 核對 shared wait/wake、EAGAIN、EINTR |
| 控制 socket | [poll(2)](https://man7.org/linux/man-pages/man2/poll.2.html) | 區分資料可讀與關閉／錯誤事件 |
| GCC atomic | [GCC atomic built-ins](https://gcc.gnu.org/onlinedocs/gcc/_005f_005fatomic-Builtins.html) | 核對編譯器 memory-order lowering |
| process wait | [wait(2)](https://man7.org/linux/man-pages/man2/wait.2.html) | 核對 worker 回收與退出狀態 |
| C++ shared atomics | [C++ atomic_ref draft](https://eel.is/c++draft/atomics.ref.generic) | 核對 alignment、lifetime 與 atomic access |
| C++ object lifetime | [C++ object lifetime draft](https://eel.is/c++draft/basic.life) | 核對 mapped storage 中物件生命週期 |
| 編譯器可以重新讀取變數 | [Linux memory-barriers.txt](https://www.kernel.org/doc/Documentation/memory-barriers.txt) | 核對 `READ_ONCE()` 要防的事 |
| 共享記憶體的 double fetch | [Xen XSA-155](https://xenbits.xen.org/xsa/advisory-155.txt)、[Linux 核心的調查（USENIX Security 2017）](https://www.usenix.org/conference/usenixsecurity17/technical-sessions/presentation/wang-pengfei) | 同一類錯誤在別處的實例；數字取自摘要 |

## 作品背景

[JiaChangGit/Kernel_lab](https://github.com/JiaChangGit/Kernel_lab) 是 C／C++ 與 Linux 開發的背景參考。本專案仍以自身 PLAN、程式與測試證據為準。

ai-general-framework 唯讀；配置與命令見[開發環境](docs/development/README.md)。可分享的經驗與交給 Claude Code 的建議報告在 [docs/framework/](docs/framework/README.md)。
