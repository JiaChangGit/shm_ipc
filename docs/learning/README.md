# 學習路線

這份教材配合專案進度閱讀。每一階段先把程式與驗證做好，再從實際輸入追到輸出，說明設計理由、容易出錯的地方，以及怎麼交代證據與限制。

讀者以熟悉 C／C++、接觸過 Linux 系統程式的背景為起點。Rust 已改為選配；主線教材先以 C／C++ 和 Linux 系統程式為準。

Phase 0–9 教材保留各階段的實作證據與當時決策；現行範圍以 [PLAN §15](../PLAN.md) 為準。舊文提到的 Rust、loom 或進階實驗不會自動成為待辦。

| 階段 | 閱讀材料 | 讀完後應能說明 |
|---|---|---|
| Phase 0 | [環境、共用測試向量與驗證紀錄](phase-0.md) | 工具版本與執行能力有何差別；如何讓 C 與 C++ 共用資料向量與統計規則 |
| Phase 1 | [等待協定的窮舉模型](phase-1.md) | 用交錯、FIFO store buffer 與實際反例解釋 lost wakeup、EOS 與等待前 flush；說明有限模型的保證邊界 |
| Phase 2 | [C 共享記憶體核心](phase-2.md) | 從 ABI、資源歸屬與 lease 追到資料發布/釋放；解釋單讀快取、範圍檢查與 sanitizer 證據 |
| Phase 3 | [等待、通知與 deadline](phase-3.md) | 解釋 epoch／recheck／futex 的握手、自動 flush、條件通知、時間切片、控制 fd 與測試證據 |
| Phase 4 | [Controller、worker 與程序回收](phase-4.md) | 從 fd 繼承、控制 frame 追到啟動、排空、crash abort 與退出驗證；解讀統計與量測邊界 |
| Phase 5 | [Harness、故障掃描與證據判定](phase-5.md) | 從案例選取追到 JSON、程序清理與完整性判定；區分 syscall 掃描、soak 與記憶體影像 fuzz 的保證 |
| Phase 6 | [C++20 的資源歸屬與共享協定](phase-6.md) | 從 move-only owner、借用 lease 追到 atomic_ref、作用域內的 waiter 登記與程序收尾；區分 6a／6b 的歷史證據與最終 Gate |
| Phase 7 | [C 與 C++ 的跨語言互通](phase-7.md) | 說明各自通過的測試為何不能證明互通；用植入的配置錯誤解釋等待切片如何蓋住遺失的喚醒，以及判定要看什麼 |
| Phase 8 | [量測、報告與能下的結論](phase-8.md) | 從一次執行追到一個數字；用計數解釋吞吐量的差距；說明延遲測試實際怎麼送、哪些比較不能下結論 |
| Phase 9 | [設計說明](../design-notes.md) | 不看筆記說明全貌、關鍵取捨與界線；指出每個主張的證據與沒有涵蓋的範圍 |

想先看到錯是怎麼發生的，可以玩[這一頁](https://jiachanggit.github.io/shm_ipc/)：兩個程式誰先走由你決定，每一步都是真的跑過的紀錄。

另外有一課不屬於任何階段，隨時可以讀：[檢查過的數字，用的時候被改掉了](double-fetch.md)。對方在你檢查的同時改寫記憶體，會發生什麼；以及為什麼程式碼只讀一次，編譯出來卻讀了兩次。約 6 秒就能自己重現。

做這個專案時碰到的另外八個錯，各寫成一篇短文：[做這個專案時碰到的錯](mistakes/README.md)。

專案的行為定義以 [PLAN.md](../PLAN.md) 為準，完成狀態看 [PROGRESS.md](../../PROGRESS.md)，實際執行證據放在 [reports/](../../reports/)。教材中的預期輸出只用來協助判讀；某次執行是否通過，仍需回到該次報告與命令結果。

你先前的 [Kernel_lab](https://github.com/JiaChangGit/Kernel_lab) 涵蓋字元裝置、共享記憶體、程序與檔案描述元，可作為背景。這份教材從本專案的程式、測試與報告說明資料所有權、同步和故障處理；結論以可重跑的證據為準。
