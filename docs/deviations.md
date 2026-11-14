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
