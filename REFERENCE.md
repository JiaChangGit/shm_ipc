# 參考資料

## 專案規格與證據

- [PLAN](docs/PLAN.md)：由原始 v3 Markdown 複製，往後的唯一規格入口。舊 HTML 不作實作依據。
- [PROGRESS](PROGRESS.md)：已完成階段、狀態與報告。
- [Phase 0 帶讀](docs/learning/phase-0.md)：環境探測與共用測試向量的程式解說。
- [等待協定模型](model/README.md)：狀態、SC／TSO 與反例的使用方式；模型結果不代替後續語言實作的驗證。
- [C 核心介面](c/include/ipc.h)、[Phase 2 帶讀](docs/learning/phase-2.md)：共享 ABI、資源歸屬、lease 與 copy API。
- [Phase 3 帶讀](docs/learning/phase-3.md)：等待／通知、deadline、自動 flush 與原生測試的證據界線。
- [環境報告](reports/environment.json)、[Phase 0 報告](reports/phase-0.json)：實際命令與當時結果；硬體、工具或程式改變後需重跑。
- [Phase 1 報告](reports/phase-1.json)、[模型完整結果](reports/phase-1-model.json)：各組參數的狀態數、預期比對、反例與最後狀態。
- [Phase 2 報告](reports/phase-2.json)、[C 能力探測](reports/phase-2/capabilities.json)：各 preset 的原始輸出、竄改檢查與實際 syscall 能力。
- [Phase 3 報告](reports/phase-3.json)、[傳輸觀察值](reports/phase-3/traffic.json)：三模式、長切片跨程序等待、EAGAIN 與 late_ready；futex 呼叫次數不能直接當作睡眠次數。

## 原始資料

| 主題 | 來源 | 使用方式 |
|---|---|---|
| memfd 與 seals | [memfd_create(2)](https://man7.org/linux/man-pages/man2/memfd_create.2.html) | 實作 session 時核對 flags、seals 與失敗條件 |
| futex | [futex(2)](https://man7.org/linux/man-pages/man2/futex.2.html) | 實作 shared 等待與通知時核對語意 |
| futex 等待 | [FUTEX_WAIT](https://man7.org/linux/man-pages/man2/FUTEX_WAIT.2const.html) | 核對相對 timeout、EAGAIN、EINTR 與喚醒後重新檢查 |
| 控制 socket 事件 | [poll(2)](https://man7.org/linux/man-pages/man2/poll.2.html) | 區分可讀資料與關閉／錯誤，不由 POLLIN 推論 EOF |
| futex_waitv | [Linux futex2](https://docs.kernel.org/userspace-api/futex2.html) | 核對合法 entry、32-bit word 與絕對 timeout |
| GCC 原子操作 | [GCC atomic built-ins](https://gcc.gnu.org/onlinedocs/gcc/_005f_005fatomic-Builtins.html) | 核對執行期 memory-order 參數的處理；本機指令仍以實際反組譯為準 |
| 行程結束與回收 | [wait(2)](https://man7.org/linux/man-pages/man2/wait.2.html) | 核對 wait4、signal 與退出狀態 |
| C++ 共享欄位存取 | [C++ atomic_ref](https://eel.is/c++draft/atomics.ref.generic) | 實作 C++ 版時核對生命週期、對齊與原子操作條件 |
| Rust 原子操作 | [std::sync::atomic](https://doc.rust-lang.org/std/sync/atomic/) | 實作 Rust 版時核對 ordering 與安全條件 |
| loom | [loom 官方原始碼與說明](https://github.com/tokio-rs/loom) | Phase 7 再核對當時版本與 cfg 用法 |

這些是後續按需查閱的入口，不表示目前已驗證相關核心實作。以來源目前內容為準；來源與 PLAN 衝突時記錄偏離原因。

## 既有作品與框架

[Kernel_lab](https://github.com/JiaChangGit/Kernel_lab) 作為 C/C++ 與 Linux 開發經驗的背景參考，其中 `linux-ipc-benchmark` 和 `fwsh` 可用來銜接 mmap、等待、fork/exec 與 fd 生命週期。新專案的模型、測試與保證範圍仍以自身程式和證據為準。

`ai-general-framework` 透過[開發環境](docs/development/README.md)記錄的共享來源使用，僅讀取工具與技能。來源路徑和本機回復資料放在不進版控的 `.agf/`；可分享的使用經驗與改善提案放在 [docs/framework/](docs/framework/README.md)。
