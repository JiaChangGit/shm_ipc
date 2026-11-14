# Phase 3：讓等待、發布與喚醒接成同一份協定

Phase 2 已經能把訊息寫進 ring，透過 tail 發布，再由 Consumer 讀取並釋放。接下來的問題是：ring 暫時空了或滿了，呼叫端要怎樣停止忙碌輪詢，又不會錯過讓自己繼續執行的那次變化？

本階段依 [PLAN §7、§13.3](../PLAN.md) 實作等待、通知、deadline、自動 flush 與測試 hook。Phase 1 的模型先說明哪些交錯會出錯；這一階段則要在真正的 Linux futex、執行緒與程序上驗證 C 程式。

本階段的[驗收報告](../../reports/phase-3.json)保留命令、原始輸出與範圍限制；[傳輸觀察值](../../reports/phase-3/traffic.json)另外列出每個 mode 的 futex 呼叫、EAGAIN 與 late_ready。修改來源後要重新驗證，舊報告不代表新版本已通過。

## 從一次空 ring 的接收開始

假設 capacity 為 2，`head=tail=0`，session 正在 RUNNING。Consumer 呼叫接收介面，得到 `WOULD_BLOCK`，表示這次觀察還沒有可讀訊息。這個結果不能直接當成「現在可以安全入睡」。

Producer 可能就在 Consumer 檢查完之後發布 position 0，增加通知版本並呼叫 wake。如果當時 Consumer 還沒睡下，wake 不會替它留下一枚通知。Consumer 接著照舊觀察入睡，就可能把已經可讀的資料留在 ring 裡。

因此協定要分開處理三件事：

| 資訊或動作 | 用途 |
|---|---|
| predicate | 依 state 與 head／tail，判斷現在是否應回去執行 queue 操作 |
| epoch | 記錄從哪一個通知版本開始準備等待 |
| futex compare-and-wait | 版本仍相同才入睡；版本已變就返回，重新檢查 predicate |

epoch 不是訊息數，也不是可讀條件。即使 wake 發生過、futex 返回 0，Consumer 仍須重新檢查 queue；反過來，即使 futex 返回 `EAGAIN`，也不表示發生了錯誤。

## 三種 notify mode 改變了什麼

`notify_mode` 保存在共享 header，session 建立後兩端採用同一個值。它不能由 Producer 與 Consumer 各自決定，否則一端可能選擇不通知，另一端卻正在睡眠。

| 模式 | 資料發布／格子釋放端 | 等待端 |
|---|---|---|
| POLL | 不做 queue futex 通知 | 用 CPU pause 輪詢，仍檢查 deadline 與生命週期 |
| ALWAYS | 發布位置後增加 epoch，再 wake | spin 用完後，按版本與 predicate 進入 futex |
| COND | 先看 waiters；有等待者才增加 epoch 並 wake | 先登記 waiter，再記版本、重新檢查與入睡 |

POLL 省去了 queue 等待路徑的 futex，但不代表它沒有代價：沒有進展時仍占用 CPU。ALWAYS 容易解釋，每次通知都會走 syscall。COND 減少某些不必要通知，卻需要更嚴格的記憶體順序。

這些是路徑與取捨，尚不是效能量測結果。不能因為 COND 少呼叫某些 wake，就先斷定它在所有工作負載都比較快。

## 等待入口先處理自己握住的資料

等待不是只看對端。呼叫端可能先拿著尚未公開的資料或空間，正好阻止對端前進。

以 capacity 2、batch 2 為例，Producer 已 stage 兩筆，私有的 staged 為 2，共享 tail 仍為 0。如果它直接等 writable，Consumer 仍看見空 ring，也可能等 readable。兩端各自等待對方，卻沒有先交出對方所需的資源。

`wait_writable()` 因此要先呼叫 `ipc_send_flush()`。共享 tail 變成 2，Consumer 才能讀走兩筆並推進 head。對稱地，`wait_readable()` 先呼叫 `ipc_recv_flush()`，讓 Producer 看見 Consumer 已完成的釋放。

| 等待方向 | 入等待前必須完成 |
|---|---|
| Producer 等空位 | 發布已 staged 的訊息 |
| Consumer 等資料 | 釋放已 deferred 的格子 |

若呼叫端還握著未完成的 claim 或 peek，flush 會依 lease 狀態回報 `INVALID_STATE`。等待函式不能悄悄幫它 stage 不知道長度的訊息，也不能替它結束尚未讀完的 lease。

## ALWAYS：版本、重新檢查與入睡的順序

通知端的順序是：

```text
寫完 slot → 發布 tail → 增加 ne_epoch → wake
```

Consumer 準備睡眠時則是：

```text
讀 ne_epoch → 重新檢查 state/tail → futex_wait(expected_epoch)
```

Producer 的發布可能落在幾個位置：

| 發布時機 | Consumer 如何避免睡錯 |
|---|---|
| 在記下 epoch 前 | acquire 觀察到新版本後，重新檢查能觀察相應發布 |
| 記下 epoch 後、重新檢查前 | predicate 可能直接變成可執行，無須入睡 |
| 重新檢查後、futex 比對前 | kernel 發現 epoch 不符，回 `EAGAIN` |
| futex 已經排入等待後 | wake 喚醒當時睡在該 word 上的等待者 |

若把 epoch 讀取搬到重新檢查之後，就可能先看見空 ring，再讀到 Producer 已更新的新 epoch。此時 futex 比對恰好相等，無法知道空 ring 的觀察早已過期。這正是 [Phase 1](phase-1.md) 的 `always_epoch_after_recheck` 變體要找的錯誤。

## COND：少發通知，不能少掉必要順序

COND 的困難是避免兩端同時相信舊值：通知端認為沒有 waiter，等待端則認為還沒有資料。若兩個 store 都留在各自的 store buffer，單靠每一端「自己已寫入」不足以排除這個交錯。

在 not-empty 方向，四個操作使用 seq_cst：

```text
Producer: tail.store → ne_waiters.load
Consumer: ne_waiters.store(1) → recheck tail.load
```

若通知端在全序中先看到 waiter，便發送通知；若它讀 waiter 的位置更早，tail 的發布也更早，等待端後面的重新檢查就不能仍把這次發布當成不存在。not-full 方向以 head 與 Producer waiter 對稱處理。

要一起核對的不是只有 `waiters.store(1)`，還包括發布位置的 store、通知端的 waiter load，以及等待端重新檢查位置的 load。漏掉其中一個，就不能沿用這份論證。

waiter 也要在離開等待路徑時清除。重新檢查已可執行、futex 返回、deadline 到期、控制端死亡或系統錯誤，都不應留下「仍有人準備睡」的錯誤標記。

## predicate 為什麼不只判斷有沒有資料

等待函式的工作是決定何時回到 queue API。實際的 Status 仍由下一次 claim 或 peek 回報，所以 predicate 要包含錯誤與結束情況。

例如 Consumer 看到 DRAINING 且已排空，下一次 peek 應得到 `END_OF_STREAM`；看到 ABORTED，應得到 `SESSION_ABORTED`。若共享 tail 被竄改到不合法範圍，下一次 peek 應得到 `PROTOCOL_ERROR`。這些情況都不能繼續等「下一筆資料」。

predicate 本身不應 claim、peek 或消耗訊息。它沿用 state 先於 tail 的讀取順序，只根據這次保存的共享值與 endpoint 私有副本判斷。若用真正的 peek 取代它，可能留下 peeked lease，改變下一次接收的狀態。

## deadline 與切片是兩種時間

`send_until()`、`recv_until()` 接受 `CLOCK_MONOTONIC` 的絕對 deadline。futex WAIT 使用相對 timeout，所以每次入睡前都要重新計算剩餘時間。

```text
本次最多等待時間 = min(deadline - 現在, wait_slice_ms)
有 control fd 時，再把這次切片限制在 50 ms 以內
```

切片到期只代表這次 futex 返回，等待迴圈仍要檢查 predicate、控制 fd 與總 deadline。它不能每醒來一次就重新給自己完整的 200 ms，也不能在 `EINTR` 後把總期限往後移。

PRE_WAIT 測試 hook 位於重新檢查之後、futex 之前。hook 可能故意延遲一段時間，因此返回後必須重新取時鐘；若繼續沿用 hook 前的 now，就可能超過總期限，甚至在無號減法中把已過期的時間變成巨大的正數。

POLL 與 spin 路徑也不能略過時間與控制檢查。實作在 spin 時每 1024 次更新時鐘；control fd 的檢查間隔使用 50 ms。即使測試把 `wait_slice_ms` 設為 5000，只要設定了 control fd，futex 切片仍會被限制在 50 ms，避免對端關閉後還睡到五秒切片結束。這些檢查發生在程式得到執行的期間，並不是對 Linux 排程延遲的即時性保證。

## 控制 fd 的可讀，不等於對端已死亡

控制通道可能因為有 frame 而出現 POLLIN。等待函式不擁有解讀、消耗控制 frame 的責任，所以不能把可讀事件一律當成 EOF，也不能把 frame 讀走後丟棄。

要分清楚的情況包含：

| 觀察 | 意義 |
|---|---|
| 尚無事件 | 目前沒有可報告的控制變化 |
| `POLLIN` | frame 留給控制層，不在等待函式消耗 |
| `POLLHUP`／`POLLRDHUP`／`POLLERR` | 等待層回報 `PEER_LOST` |
| `POLLNVAL` 或 poll 失敗 | 回報 `SYSTEM_ERROR`，不能偽裝成正常等待 |

目前的 `check_control()` 只看 poll 事件，不呼叫 recv 或 peek。這也避開一個容易誤判的邊界：`SOCK_SEQPACKET` 可以承載零長度 packet，讀取這筆 packet 也可能得到零，不能單憑這個零值就認定 peer 已關閉。普通 frame 與零長度 frame 都由控制層自行處理。

Phase 3 只建立這個等待邊界。完整 Controller、START frame、worker 生命週期與 crash abort 在 Phase 4 才會接上，不能以本階段的 fd 檢查替它們做完成宣告。

## 從 C 介面追進實作

公開介面定義在 [ipc.h](../../c/include/ipc.h)，等待邏輯在 [wait.c](../../c/src/wait.c)。先區分呼叫端要的是哪一層結果：

| 介面 | 回傳 OK 的意義 |
|---|---|
| `ipc_wait_readable()`／`ipc_wait_writable()` | 現在應再試一次 queue 操作，尚未消耗或送出訊息 |
| `ipc_recv_until()`／`ipc_send_until()` | 資料操作已成功；其他 Status 依原語意回報 |

因此收到 wait 的 OK 後，呼叫端不能直接假設已取得 payload。`*_until` 才是把 try 操作與等待迴圈接在一起的便利介面；它不能延長呼叫端傳入的 deadline。

`ipc_wait_opts` 是 endpoint 私有設定，不會重寫共享 header 的 notify mode。它包含固定 `spin_limit`、`spin_auto`、`wait_slice_ms`、借用的 `control_fd`、一次性的 `pre_wait_sleep_ms`，以及 chaos 的啟用與 seed。傳入 NULL 會使用固定 spin 0、50 ms 切片、沒有控制 fd；自行建立 options 時，`control_fd=-1` 才表示不監看。

PLAN 中的 `--spin`、`--hook` 與 `--chaos` 是完整 worker CLI 的設計名稱。這一階段先透過 C options 和單元測試設定這些行為；目前不能把它們貼進尚未完成的 `ipc-c run` 命令，就宣稱已能執行整個 session。

## spin 與 chaos 各自能改變什麼

固定 spin N 表示在準備入睡前，最多做指定次數的 pause 與重新檢查。自適應模式則保留私有上限 L：初值 256、範圍 16 到 16384，每 32 次等待做一次較長探測。

成功時的更新式是：

```text
L = clamp((3 × L + 2 × k + 16) / 4, 16, 16384)
```

失敗則將 L 減半，下限仍是 16。k 是這次真正做過的 spin 次數；公式使用非負整數除法。這些規則與 [Python 參考向量](../../scripts/ipc_pattern.py) 相同，U17 用固定輸入檢查結果。

chaos 則在指定注入點推進可重現的偽隨機狀態，偶爾延遲短時間，以增加交錯機會。它能重現注入序列，不能固定 Linux 排程，也不能替代狀態模型。預設關閉的測試 hook，不應被當成正式效能量測的設定。

## 如何判讀等待統計

futex 回傳值需要和 predicate、deadline 一起看：

| 結果 | 後續動作 |
|---|---|
| 0 | 重新檢查，可能是通知或 spurious wakeup |
| `EAGAIN` | epoch 已與 expected 不同，重新檢查 |
| `EINTR` | 沿用原 deadline，重新檢查 |
| `ETIMEDOUT` | 切片到期，重新檢查；總 deadline 未到不應直接當成操作逾時 |
| 其他 errno | 回報 `SYSTEM_ERROR` |

`late_ready` 計算 futex 切片到期時，predicate 卻已可執行的次數。它能幫忙揭露「資料已經到了，卻靠 timeout 才醒來」的路徑。單一數值仍須配合測試設計判斷，不能由任意一次工作負載的非零值直接推論唯一根因。

統計由 `ipc_endpoint_get_wait_stats()` 取得，欄位包含 `futex_waits`、`futex_wakes`、`futex_eagain`、`futex_eintr`、`slice_timeouts`、`op_timeouts`、`late_ready` 與 `spin_limit_final`。Endpoint 仍由一條 owner thread 操作；不能在它持續更新非 atomic 統計時，從另一條執行緒任意讀取快照。測試應在操作停止或 join 後檢查。

`ipc_endpoint_take_wait_wake()` 會消耗「剛從 futex 返回」的標記。未來 latency 統計在成功 peek 後使用它，才不會把第一次等待之後的所有 fast-path 訊息都算進 after-wait 樣本。這個標記記錄的是 futex 呼叫曾經返回，包含 `EAGAIN` 等路徑；它本身不能證明這次呼叫實際睡過，也不能單獨證明是某筆資料的通知將它喚醒。

U15 特別把切片拉到 5000 ms，並要求 `late_ready == 0`。若通知丟失，較長的切片不容易把問題偽裝成短暫延遲。這是測試放大失敗徵兆，不是靠放寬 timeout 讓程式通過。

## 驗收命令與覆蓋範圍

在專案根目錄的 WSL/Linux 建置：

```bash
python3 -B scripts/build_all.py --engine c --preset release,asan,tsan
ctest --test-dir build/c/release --output-on-failure
ctest --test-dir build/c/asan --output-on-failure
ctest --test-dir build/c/tsan --output-on-failure -R '^U14$'
```

TSan 的目標仍是單一程序的雙執行緒 queue，依 PLAN §11.4。U15 的父子程序傳輸由 Release 與 ASan 跑；不能把 TSan 的 U14 通過擴大解釋成已驗證跨程序的語言記憶體模型。

需要聚焦一次行為時可直接執行：

```bash
build/c/release/ipc-unit U11
build/c/release/ipc-unit U12
build/c/release/ipc-unit U15
build/c/release/ipc-unit U17
build/c/release/ipc-wait-edges
build/c/release/ipc-state-wait
```

| 測試 | 要回答的問題 |
|---|---|
| U8 | state 變化與原本的 claim／peek 規則是否仍一致 |
| U11 | 空 queue 的 200 ms 操作期限是否正確處理 |
| U12 | Producer 等空位前是否發布 staged；Consumer 等資料前是否釋放 deferred |
| U14 | 三種模式下各跑 copy 與 batch 8，雙執行緒是否依序送收 |
| U15 | 父子程序的 shared futex 是否能保持進展，是否靠切片逾時才看見資料 |
| U17 | 自適應 spin 是否與共用公式及向量一致 |
| wait_edges | 控制 frame、非同步關閉、signal、無資料喚醒，以及 chaos 的固定序列與停用路徑 |
| state_wait | 真正的 session API 改 state 後，兩個 epoch 是否遞增、等待是否結束並回報正確狀態 |

### 補充測試如何區分錯誤原因

[wait_edges.c](../../c/tests/wait_edges.c) 的第一個測試先把一筆普通 frame 放入控制 socket，讓空 queue 繼續等待。預期結果是 queue 等待到期，而 frame 仍完整留在通道中；接著用零長度 packet 重做同樣的檢查。最後由另一條執行緒在指定時間關閉 peer，確認即使 options 的切片是 5000 ms，也會依控制檢查的界線回報 `PEER_LOST`。

第二個測試讓空 queue 等到原本的 200 ms deadline，同時向等待執行緒送出多次 `SIGUSR1`。測試會確認 `futex_eintr` 確實增加，並檢查等待耗時仍落在 200–400 ms。訊號發送排程會延續到原期限之後，因此若實作每次收到 `EINTR` 都重設完整期限，這個測試就有機會直接暴露延長，而不只是證明 handler 執行過。

第三個測試不發布任何資料，只呼叫 wake，並要求 kernel 的回傳值確認它確實叫醒了一個等待者。Consumer 醒來後仍應看到空 queue，繼續檢查直到 `TIMEOUT`；不能只因 futex 返回零就把 wait 當成成功。測試也核對等待標記可以取走一次，之後再取便是 false。

這三項測試分別保留事件與結果的區別：有控制資料不等於死亡、被 signal 打斷不等於取得更多時間、被喚醒也不等於已有可讀資料。時間範圍是測試的驗收條件，仍須搭配當次原始輸出判斷，不能把一次本機結果當成所有負載下的延遲保證。

同一個 executable 還檢查 chaos：seed 1、Consumer role 2，走過 128 個 hook 後，狀態值與 Python 的 mix 參考一致，且 L0 確認發出兩次 nanosleep。停用 chaos 後，相同呼叫不改變亂數狀態，也不發出睡眠 syscall。這驗證注入序列與開關，不代表 OS 會重現相同排程。

[state_wait.c](../../c/tests/state_wait.c) 則使用真正的 memfd session。等待端登記 waiter 後，另一條執行緒發布 DRAINING、STOPPING 或 ABORTED；測試要求兩個 epoch 都增加、waiter 清除，並由下一次 peek／claim 取得 EOS、SHUTTING_DOWN 或 SESSION_ABORTED。這個交錯可以走重新檢查、EAGAIN 或真實喚醒，不能僅憑測試結束就說它一定曾進入 kernel 睡眠。

另外，[獨立審查紀錄](../../reports/phase-3/review.json) 注入了等待與通知錯誤。通知失敗時，資料可能已經發布，核心會回報 SYSTEM_ERROR；呼叫端不能直接把它當作「尚未送出」再送一次。這是錯誤處理的邊界，也說明為什麼 queue 的資料狀態與 syscall 結果要分開檢查。

最終狀態以 [PROGRESS.md](../../PROGRESS.md) 與實際報告為準。這裡的命令說明如何重做檢查，沒有把尚未執行的環境預先標成通過。

## 練習與答案

### 1. futex 返回 `EAGAIN`，應該視為一次失敗的接收嗎？

<details>
<summary>答案與檢查依據</summary>

不應直接視為接收失敗。kernel 發現 epoch 已改變，所以沒有入睡；等待迴圈應重新檢查 predicate，再回到 queue 操作。對照 PLAN §7.2、§7.5。

</details>

### 2. 為什麼 Controller 改 state 時不能只在 waiters 非零才 wake？

<details>
<summary>答案與檢查依據</summary>

state 可能讓兩個方向都不應繼續等待，例如 ABORTED；Controller 不參與 queue 兩端的條件通知握手。規格要求它無條件增加兩個 epoch 並喚醒等待者，讓下一次 predicate／queue 操作觀察生命週期變化。

</details>

### 3. PRE_WAIT 延遲結束後，直接用進入 hook 前的剩餘時間可以嗎？

<details>
<summary>答案與檢查依據</summary>

不可以。hook 花掉的時間也屬於操作期限的一部分。應重新取 `CLOCK_MONOTONIC`，先判斷 deadline 是否已到，再計算相對 futex timeout，避免延長期限或無號下溢。

</details>

### 4. control fd 出現 POLLIN，為什麼不能直接回 PEER_LOST？

<details>
<summary>答案與檢查依據</summary>

POLLIN 也可能代表已有控制 frame。等待層把 frame 留給控制層，只依關閉或錯誤事件判斷 peer 狀態。零長度 `SOCK_SEQPACKET` 也要保留，不能因為某次 recv 可能回零就把正常 packet 誤判成 EOF。

</details>

### 5. 自適應 spin 與 chaos 測試通過，是否能證明沒有 lost wakeup？

<details>
<summary>答案與檢查依據</summary>

不能。spin 改變等待策略，chaos 增加某些交錯出現的機會；它們沒有窮舉所有執行。應連同協定的記憶體順序、Phase 1 模型、單元測試、跨程序測試與未覆蓋限制說明。

</details>
