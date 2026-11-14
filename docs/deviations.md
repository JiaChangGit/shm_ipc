# 規格修正紀錄

## D001：latency 模式需要在複製前後取樣

2026-11-14，Phase 4。PLAN §9.3 要求 `copy + batch 1` 直接呼叫
`send_until / recv_until`；但 §9.6 要求 Producer 在 stage 前取 timestamp，
Consumer 在 peek 成功後、複製前取 timestamp。既有 until API 把這些動作包在
函式內，呼叫端無法放入取樣點。

最小修正：只有 `--latency` 啟用時，worker 明確呼叫 claim / stage / flush 與
peek / defer / flush，並在指定位置取時鐘。`--api copy` 仍使用私有 buffer
與 slot 之間的複製；非 latency 的 `copy + batch 1` 照常使用 until API。
不修改共享 ABI、queue 演算法、阻塞協定與統計欄位。後續語言依此行為實作。

## D002：STOPPED 後仍須驗證退出結果

2026-11-14，Phase 4。PLAN §8.1 稱終止狀態不能再轉移，但 §8.4 要求設
STOPPED 後才等 EOF 與 wait4，並明定任何非零或 signal 結束仍須 abort。
因此 STOPPED 在退出驗證完成前只代表資料面停止，允許因退出失敗轉成
ABORTED。驗證完成後才把 session 寫為 OK；不允許重新進入 RUNNING。

## D003：batch 的 crash 計數在發布邊界判斷

2026-11-14，Phase 4。PLAN §13.3 的「訊息計數達到 N」在 batch 模式可能
跨過 N，例如 batch 8 在一次發布時由 496 到 504。發布與釋放點以該批涵蓋的
最後一筆為計數，首次達到或超過 N 即注入，避免指定 500 卻永不觸發。
BEFORE_SLOT_WRITE / BEFORE_SLOT_READ 仍逐筆判斷；BEFORE_WAIT 另計即將呼叫
futex_wait 的次數。Controller 的 N 仍是到達指定點後的毫秒數。

## D004：收到 START 時狀態可能已向前推進

2026-11-14，Phase 4。PLAN §8.2 要求 worker 收到 START 後檢查 RUNNING。
但兩個 worker 的排程沒有先後保證：只送一筆時，Producer 可能先完成，
Controller 已設 DRAINING，Consumer 才讀到原先送出的 START。極短的 duration
也可能在 worker 被排程前進入 STOPPING。嚴格要求相等會把正常執行判成失敗。

最小修正：完整且合法的 START 之後，Producer 接受 RUNNING / STOPPING，
Consumer 接受 RUNNING / STOPPING / DRAINING，接著依既有 queue 狀態規則操作。
ABORTED 對應退出碼 2；INIT / READY / STOPPED 仍拒絕。不增加訊息種類或狀態 writer。

## D005：整批工具中斷後的測試續跑

2026-11-14，Phase 5。第一次 Release Gate 的外層工具設定了 3600 秒整批上限，
在 197 個案例已完成、chaos 第 99 組執行中時中斷。已完成案例均為 PASS；
最後兩個案例沒有完整 harness 驗收結果。中斷後確認 Controller 與 worker 均已退出。
這是整批工具預算不足，不能把它寫成原命令成功，也不能改動單例的 timeout 或注入條件。

最小修正：harness 支援明確的續跑來源。沿用前一批 PASS 前，必須比對原始來源
fingerprint、完整案例目錄及參數，確認 C engine、共用檢核、案例設定均未改動，
並逐項重驗舊紀錄。新增續跑功能之外，原有判定函式須與保存的原始碼 AST 相同。
已記錄 FAIL 的案例拒絕沿用或自動重試；缺少完整紀錄的案例重新建立 session 執行。
新報告分別列出沿用與新執行的案例，只有完整案例集合全部驗證成功才可 PASS。

原中斷命令、退出碼 124、來源與輸出全部保留。資料面、單例時限、workload、seed
與通過條件不變；這項調整只處理驗證工具的中斷與證據接續。
