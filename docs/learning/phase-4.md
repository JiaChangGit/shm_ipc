# Phase 4：把 ring 接成能啟動、排空與回收的程序

前一階段已經能在 ring 空或滿時等待，也能用 state 變化叫醒等待者。現在要把這些介面放進三個真正的程序：Controller 建立 session，Producer 發布訊息，Consumer 驗證並釋放格子。

這一階段要回答的問題是：誰有權宣告「不會再有資料」？一端突然死掉，另一端怎麼離開等待？收到 DONE 之後，為什麼還要等 EOF 與 `wait4()`？本篇從一個十筆訊息的輸入追進實作，再說明 crash、統計與驗證邊界。

行為依 [PLAN §8–§10](../PLAN.md)，四項規格釐清放在 [deviations.md](../deviations.md)。本階段的實際命令、退出碼與輸出以[驗收報告](../../reports/phase-4.json)與[最終統計檢核](../../reports/phase-4/verified/runtime-checks.json)為準；本文中的小數值推演會明確當作例子，不冒充某次排程的觀察紀錄。

## 先跑完一個 session

在專案根目錄的 WSL/Linux 執行：

```bash
python3 -B scripts/build_all.py --engine c --preset release,asan,tsan
build/c/release/ipc-c run --messages 10 --capacity 4 --batch 8 --varlen --notify cond --out-dir /tmp/shm-p4-learning
```

Windows 的 PowerShell 可以透過既有 launcher 執行同一個 Linux 程式：

```powershell
python scripts/dev.py build/c/release/ipc-c run --messages 10 --capacity 4 --batch 8 --varlen --notify cond --out-dir /tmp/shm-p4-learning
```

成功時，Controller 的 stdout 會有一行：

```text
RESULT status=OK sessions=1 out=/tmp/shm-p4-learning
```

這個命令要求送十筆，而不是執行十秒。`--capacity 4` 限制同時占用的格子數，`--batch 8` 則是 worker 想累積到幾筆才主動發布或釋放；它沒有把容量加大。batch 大於 capacity 仍能完成，正好能檢查「等待前先 flush」有沒有接進完整 worker。

輸出目錄包含四個檔案：

| 檔案 | 寫入者與用途 |
|---|---|
| `live.json` | Controller 在兩個 worker 啟動後，以暫存檔再 rename 記下三個 pid；供外部觀察與故障注入使用 |
| `producer.s0.json` | Producer 的操作筆數、位元組數、等待與量測統計 |
| `consumer.s0.json` | Consumer 的接收、驗證、等待與 latency 統計 |
| `controller.json` | 所有 session 的結果、最終 head／tail、worker 退出原因與 `wait4` 的資源使用資料 |

重新實驗時建議換一個輸出目錄，避免把上次留下的 worker 統計誤認為本次結果。Crash 可能發生在檔案寫入之前；某份 worker JSON 不存在，與它真的回報零筆是兩件事。`live.json` 留下 pid 也不表示程序仍存活，要再查該次執行的程序狀態。

## 三個程序各自擁有什麼

[main.c](../../c/src/main.c) 把 `run` 與 `worker` 分到 [cli.c](../../c/src/cli.c)；解析後，前者進入 [controller.c](../../c/src/controller.c)，後者進入 [worker.c](../../c/src/worker.c)。CLI 的共用參數結構定義在 [runtime.h](../../c/src/runtime.h)。

Controller 和兩個 worker 都是單執行緒程序。資料傳輸仍沿用前兩階段的 queue 與 wait；控制 socket 只處理啟動、完成與錯誤通知。

```mermaid
flowchart LR
    C[Controller]
    P[Producer worker]
    R[Consumer worker]
    H[sealed memfd<br/>Header 與 SPSC ring]
    C <-->|16-byte 控制 frame| P
    C <-->|16-byte 控制 frame| R
    C -->|建立與更新 lifecycle| H
    P -->|寫 slot、發布 tail| H
    H -->|讀 slot、發布 head| R
```

圖中的箭頭跨越程序邊界，不是同一條 C call stack。Producer 的 `send()` 控制 frame 不會直接呼叫 Controller 的函式；Controller 要從自己的 socket 讀取並解碼，才會執行相應的狀態轉移。

| 資源或欄位 | 擁有者 |
|---|---|
| 建立 memfd、session generation、Controller mapping | Controller；每個 session 建立一份新的資源 |
| `lifecycle_state`、`abort_reason`、`bench_phase` | Controller 寫入；worker 依規則讀取 |
| Producer endpoint、尚未發布的 staged 資料、tail | Producer |
| Consumer endpoint、尚未釋放的 deferred 格子、head | Consumer |
| 每條控制連線的 Controller 端 | Controller；fork 後立即關閉子端與暫時複製的 fd |
| worker 的 fd 3 | 該 worker 的 control socket；結束時關閉 |
| worker 的 fd 4 | 繼承後由 worker 負責關閉；endpoint attach 只借用它建立獨立 mapping |
| endpoint 的 mapping | 該 endpoint；close 時解除映射，不能再使用任何 lease 指標 |

共享 mapping 不等於共同擁有每個欄位的寫入權。若 Consumer 直接把 state 改成 DRAINING，即使 atomic store 本身沒有 data race，也破壞了「Producer 已經不會再發布」的生命週期保證。

## 從 fork 到 ATTACHED：fd 為什麼先搬到 10 以上

`spawn_worker()` 先建立 `SOCK_SEQPACKET | SOCK_CLOEXEC` socketpair，再以 `F_DUPFD_CLOEXEC` 把子端 socket 與 memfd 複製到至少 10 的 fd。child 才能安全地把它們 `dup2()` 成 3 與 4。

假設某次配置得到 memfd=3、parent socket=4、child socket=5，暫時複製成 socket=10、memfd=11。child 的操作就能明確寫成：

```text
dup2(10, 3)    fd 3 成為 control socket
dup2(11, 4)    fd 4 成為 memfd
execv(...)    其他帶 CLOEXEC 的 fd 關閉
```

這些號碼是用來說明分支的例子，並不是 Linux 保證每次都配置相同的 fd。真正要固定的是 exec 後的契約：3 是 control，4 是 memfd。

若直接拿原始 3、4 互相覆蓋，第一次 `dup2()` 可能先關掉第二次還需要的來源。另一個邊界是來源剛好等於目的：`dup2(fd, fd)` 不會替你清除原本的 CLOEXEC。先搬到較高號碼，可以一起排除這兩種情況。

父程序則在 fork 後立刻關閉子端 socket 與兩個暫時的 dup。其他 worker 的 control fd 都帶 CLOEXEC，否則一個不相干的 worker 可能替已死的 peer 保留連線，讓 Controller 遲遲看不到 EOF。這是 fd 所有權錯誤，不能靠縮短 poll timeout 修好。

Controller 把收到的完整 run 參數原樣轉交，另加 role、generation、parent pid 與 session index。它沒有透過 shell 拼接命令，也沒有用 `SCM_RIGHTS` 傳 fd。`--producer-exe` 與 `--consumer-exe` 因此可以換成其他遵守相同 argv、fd、控制 frame 與共享 ABI 的執行檔；本階段實際完成的是 C runtime，跨語言組合要等各語言實作與互通驗證。

## Worker 的第一個動作與 attach 檢查

worker 先呼叫 L0 包裝的 `prctl(PR_SET_PDEATHSIG, SIGKILL)`，接著比對 `getppid()` 與 Controller 傳入的 parent pid。兩個步驟處理不同的空窗：

| 父程序死亡時機 | 如何處理 |
|---|---|
| 設定 PDEATHSIG 之後 | 由 kernel 對 worker 發送 SIGKILL |
| 設定之前，worker 稍後才被排程 | `getppid()` 比對失敗，worker 退出，不進入資料面 |

Controller 維持單執行緒，讓建立 child 的執行緒與這個生命週期安排一致。這個機制保護的是 worker 存活邊界，沒有替應用程式保證 crash 當下某筆訊息已交付。

接下來，worker 忽略 SIGPIPE、安裝空的 SIGUSR1 handler、依選項設定 CPU affinity，並確認 fd 3 的 socket type。fd 4 的映射與驗證交給 [region.c](../../c/src/region.c) 和 [endpoint.c](../../c/src/endpoint.c)：檢查 seals、檔案大小、ABI、generation 與 READY 狀態，保存不可變欄位，再取得完整 mapping。

endpoint 開啟時已對自己的 attached 欄位做一次 CAS 0→1；worker 不會再重做第二次 CAS。它還會比對 attach 私有快照與 CLI 的 capacity、max_payload、notify mode、initial position、flags。這個檢查要發生在產生 payload 之前，否則依 CLI 的 4096-byte 上限寫入一個實際只有 64-byte 的 slot，會越過已驗證的配置。

attach 成功後關閉 fd 4，不會讓 mapping 立刻失效；mapping 由 endpoint 持有，最後 `ipc_endpoint_close()` 才解除。worker 完成這些步驟後才送 ATTACHED。

## 控制 frame 是固定的 16 bytes

[ctrl.c](../../c/src/ctrl.c) 明確逐 byte 編碼與解碼，格式為 little-endian 的 `u32 type`、`u32 code`、`u64 arg`。不能直接把有 padding 風險的任意 struct 當成跨語言 wire format。

| type | 方向 | 接收端能據此採取的動作 |
|---|---|---|
| ATTACHED | worker → Controller | 記下該角色已完成 attach；兩邊收齊才啟動 |
| START | Controller → worker | 允許進入資料面；仍要檢查目前的共享 state |
| PRODUCER_DONE | Producer → Controller | Producer 已完成最後 flush，之後不會再發布 |
| CONSUMER_DONE | Consumer → Controller | Consumer 已看到 EOS，並完成最後釋放 |
| FATAL | worker → Controller | 帶回 Status；Controller abort 整個 session |

收 frame 時使用 `MSG_TRUNC` 檢查真正的 packet 長度，避免把超過 16 bytes 的 packet 前半段誤當合法 frame。control 層也區分仍連線的零長度 packet 與 socket 關閉；前者不符合協定，不能當成正常 EOF。

這和 Phase 3 的等待層職責不同。等待層看見 POLLIN 時不取走 frame；本階段的控制層才負責解碼。worker 已收到 START 之後，Controller 不會再送其他命令，因此 worker 在資料迴圈看到額外控制資料會回報協定錯誤。停止依共享 STOPPING 傳達，不是靠另一個 STOP frame。

## START 不是要求 state 永遠停在 RUNNING

收齊 ATTACHED 後，Controller 設 RUNNING，再分別送 START。兩個 worker 的排程沒有先後保證。若只送一筆，可能發生：

```text
Producer 收到 START → 發布一筆 → PRODUCER_DONE
Controller 收到 PRODUCER_DONE → 設 DRAINING
Consumer 此時才收到先前的 START
```

若 Consumer 要求 state 嚴格等於 RUNNING，就會把這次合法執行拒絕。極短的 duration 也可能在 Producer 開始前就進入 STOPPING。

[D004](../deviations.md) 因此把收到合法 START 後的檢查定為：Producer 接受 RUNNING／STOPPING，Consumer 接受 RUNNING／STOPPING／DRAINING；ABORTED 走退出碼 2，INIT／READY／STOPPED 仍拒絕。接受後仍沿用 queue 的狀態規則：Producer 看見 STOPPING 就結束生產，Consumer 看見 DRAINING 則把已發布資料讀完。沒有新增一個 state writer，也沒有靠多睡一下等待排程碰巧符合預期。

## 十筆、四個格子、batch 八：追一次完整資料路徑

回到開頭的命令。省略 pattern 內容與通知細節，選擇一個可以逐步推演的交錯；位置從 0 開始。這是依程式狀態推導的範例，真實執行可以在其他位置切換程序。

| 步驟 | 呼叫端與分支 | 共享 head／tail | 私有狀態 |
|---|---|---|---|
| 1 | Producer claim、填入、stage position 0–3 | 0／0 | staged=4，尚未達 batch 8 |
| 2 | Producer 再 claim position 4，得到 WOULD_BLOCK | 0／0 | ring 已被四筆 staged 占滿 |
| 3 | `wait_writable()` 先 flush | 0／4 | staged 歸零；Consumer 現在能讀到四筆 |
| 4 | Consumer peek、驗證、defer position 0–3 | 0／4 | deferred=4，尚未達 batch 8 |
| 5 | Consumer 再 peek position 4，得到 WOULD_BLOCK；`wait_readable()` 先 flush release | 4／4 | deferred 歸零；Producer 重新取得空位 |
| 6 | 同樣處理 position 4–7 | 8／8 | 第二輪發布與釋放完成 |
| 7 | Producer stage position 8、9，達到 messages 10；離開迴圈後 flush | 8／10 | 最後兩筆不足 batch，仍必須發布 |
| 8 | Producer 寫統計、送 PRODUCER_DONE；Controller 設 DRAINING | 8／10 | Producer 承諾不再發布 |
| 9 | Consumer 處理 position 8、9，再 peek 得到 EOS；最後 flush release | 10／10 | deferred 歸零，沒有仍被自己握住的格子 |
| 10 | Consumer 寫統計、送 CONSUMER_DONE；Controller 設 STOPPED，等退出 | 10／10 | 控制與資源回收仍未結束 |

前五步要一起讀 [worker.c](../../c/src/worker.c) 的 `produce()`／`consume()`、[queue.c](../../c/src/queue.c) 的 claim／peek，以及 [wait.c](../../c/src/wait.c) 的等待入口。Producer 的 staged 與 Consumer 的 deferred 都是私有進度；對方只看得到已發布的 tail 或 head。

如果刪掉第 3 步的自動 flush，Consumer 看到 tail=0，可能一直等資料；如果刪掉第 5 步的自動釋放，Producer 看到 head=0，可能一直等空位。這個例子同時說明，batch 是發布策略，不能當成一定要湊滿才能讓對端前進的門檻。

`--api copy --batch 1` 的一般路徑直接使用 `send_until()`／`recv_until()`。lease、較大 batch 與 latency 則把 claim／stage／flush、peek／defer／flush 明確接起來，仍使用相同的核心原語。copy 的 payload 經過私有 buffer；correctness Consumer 即使選 lease，也先複製到私有 buffer 再驗證。

## DONE、DRAINING、EOF、wait4 各自證明一件事

正常結束的順序在三個程序間傳遞：

```mermaid
sequenceDiagram
    participant P as Producer
    participant C as Controller
    participant R as Consumer
    P->>P: flush 最後 staged、寫統計
    P->>C: PRODUCER_DONE
    C->>C: 設 DRAINING、bump 兩個 epoch、wake
    R->>R: 讀完已發布資料、看到 EOS
    R->>R: flush deferred、寫統計
    R->>C: CONSUMER_DONE
    C->>C: 設 STOPPED
    P-->>C: socket EOF、process exit
    R-->>C: socket EOF、process exit
    C->>C: wait4 回收兩端、驗證 exit 0
    C->>C: 釋放 session、寫最終結果
```

圖為了集中看停止順序，把 Producer 的退出畫在後面；真實執行中，它可能早在 Consumer 排空前就退出並被回收。Controller 收到 frame 與觀察到 EOF 時，也可能在同一輪讀取中一次處理完。

PRODUCER_DONE 是資料面的承諾：最後的發布已經完成，未來不會再有新資料。DRAINING 才能讓 Consumer 把「目前空了」解讀成 EOS。Consumer 仍要先讀 state、再讀 tail，不能因為較早的 tail 快照是空，就漏掉 Producer 的最後發布。

CONSUMER_DONE 表示 EOS 路徑與最後釋放已完成。EOF 只表示 socket 連線關閉，無法單獨證明 worker 是正常結束；程序可能送完 DONE 後以非零退出，或隨即被 signal 殺掉。Controller 還要以 `wait4()` 取得實際結束狀態與 rusage。

這也是 [D002](../deviations.md) 的理由：STOPPED 在退出驗證完成前只代表資料面停止，仍可能因非零退出或 signal 轉成 ABORTED。Controller 只在兩個 worker 都乾淨退出並回收後，把 session 寫成 OK。測試另外核對兩端 count 與最終 head／tail；不能把單一 DONE frame 當成所有統計都已互相比對的證明。

## 異常停止如何讓另一端離開

Controller 讀到 FATAL、在 DONE 前看到 EOF、回收出非零或 signal 結束，或遇到 watchdog／SIGINT／SIGTERM，就進入 abort。它先寫 abort reason，再以 release 發布 ABORTED，增加兩個 epoch，並對兩個方向 wake。

| reason | 意義 |
|---|---|
| 1 | worker 提前結束，或任何時候以非零／signal 結束 |
| 2 | worker 回報 FATAL，或控制協定不合法 |
| 3 | 啟動期限內未收齊 ATTACHED |
| 4 | watchdog 到期 |
| 5 | Controller 收到 SIGINT／SIGTERM |
| 6 | STOPPED 後的退出期限到期 |
| 7 | Controller 內部操作失敗 |

存活的 worker 看到 `SESSION_ABORTED` 或 `PEER_LOST`，會盡力留下統計並以 2 退出。Controller 給兩秒自行結束的期限，再對仍存活者送 SIGKILL，最後回收全部 child。正常 STOPPED 後的退出期限則是五秒；這兩個期限處理的階段不同。

Controller 使用 [session.c](../../c/src/session.c) 的內部 `ipc_session_transition_checked()` 檢查 state wake 是否失敗。既有公開的 void `ipc_session_set_state()` 也呼叫同一條發布路徑，沒有另一套狀態演算法。第一個 wake 出錯仍要嘗試第二個；此時 state 與兩個 epoch 都已發布，不能倒回舊值假裝沒有轉移。Controller 會以 INTERNAL abort，並照常完成等待、必要的 kill 與回收。

所有 wait 迴圈會定期檢查 state 與 control fd，worker 的 rate、burst 與延遲路徑也分段檢查，避免整段 sleep 把停止拖到最後。50 ms 是程式取得執行機會時的檢查界線，不能當成 Linux 在任意系統負載下的硬性排程保證。

Crash 後不修復舊 ring，也不承諾哪一筆一定交付。Producer 可能已把 tail 發布出去，還沒送通知就死亡；Consumer 也可能已讀取資料，還沒發布 head 就死亡。此時 abort 的目的是終止 session、回收資源，而不是推算一個能安全重送的 exactly-once 邊界。

## 三種注入，觀察的邊界不同

`--crash-at` 在指定程式位置執行 SIGKILL。兩種角色的五個點分別涵蓋 slot 操作前、發布／釋放前後、wake 後與即將進入 futex 前：

| 角色 | 注入點 |
|---|---|
| Producer | BEFORE_SLOT_WRITE、BEFORE_TAIL_PUBLISH、AFTER_TAIL_PUBLISH、AFTER_WAKE、BEFORE_WAIT |
| Consumer | BEFORE_SLOT_READ、BEFORE_HEAD_RELEASE、AFTER_HEAD_RELEASE、AFTER_WAKE、BEFORE_WAIT |
| Controller | AFTER_CREATE、AFTER_SPAWN、AFTER_ATTACHED、RUNNING、DRAINING |

worker 的 N 從第一筆算起；BEFORE_WAIT 另計第幾次即將呼叫 futex。batch 可能一次跨過 N，因此 [D003](../deviations.md) 定義發布／釋放點為第一次達到或超過 N 的邊界。例如 batch 8 可能在 496 到 504 的那次發布觸發 500。這不是第 500 次 flush。

注入點也需要實際走到才會觸發。POLL 不呼叫 queue wake，COND 在沒有 waiter 時也會略過 wake，因此這些路徑不會經過 AFTER_WAKE；沒有進入 futex 的執行也不會到 BEFORE_WAIT。驗證某個 crash 點時要構造會經過該點的工作負載，再檢查真正的 signal 與結果，不能只因為 CLI 接受了參數就宣稱注入成功。

Controller 的 N 是指定點之後的毫秒數。`--crash-at-syscall ROLE:N` 則在該程序第 N 次 L0 包裝呼叫的真正操作之前自殺；時鐘讀取不計入。兩者不是同一種計數，不能拿 AFTER_TAIL_PUBLISH:500 當成第 500 次 syscall。

`--chaos SEED` 在既定 hook 上推進偽隨機序列，偶爾延遲。相同 seed 可以重現注入序列，不能固定 Linux 排程。PRE_WAIT 與 start-delay hook 則用於構造特定邊界；正式效能量測不應帶這些注入。

可以用新的輸出目錄重跑：

```bash
build/c/release/ipc-c run --messages 100000 --crash-at producer:AFTER_TAIL_PUBLISH:500 --out-dir /tmp/shm-p4-crash
build/c/release/ipc-c run --messages 2003 --batch 8 --notify cond --sessions 3 --crash-at producer:AFTER_TAIL_PUBLISH:500 --out-dir /tmp/shm-p4-restart
```

第一個命令預期退出碼 2，session 為 ABORTED。第二個命令的注入只套用在 session 0，後兩個 session 使用新 memfd、generation 與 mapping；若它們正常完成，整個 run 仍因第一個 session 失敗而回傳 2。`--hook`、`--chaos` 與 syscall 注入也只套用 session 0。

Controller 自己遭 SIGKILL 時，來不及寫完整 `controller.json` 或執行 cleanup；worker 的存活邊界要由 PDEATHSIG 與父程序比對處理。這類測試必須同時記錄 Controller 的 signal 結束與 worker 是否消失，不能要求已死亡的 Controller 補寫一份成功報告。

## 統計要連同量測區間一起讀

worker 的 `count` 是該角色已完成操作的筆數，`bytes` 是 payload 長度的總和。正常 session 應符合：

```text
producer.count == consumer.count
               == tail_final - initial_position
               == head_final - initial_position
```

ABORTED 時沒有交付保證，不能強制套用這個正常結束的等式。尤其 staged／deferred 與共享進度可能停在不同位置。

| 欄位 | 判讀方式 |
|---|---|
| `verify` | gaps／dups 檢查預期 seq，len_errors 檢查長度，corrupt 檢查 correctness 的內容；任何錯誤都會走 FATAL |
| `would_block` | queue claim／peek 實際回報暫時無法前進的次數；不等於 futex 入睡次數 |
| `flushes` | 有 staged／deferred 需要發布時走到通知路徑的次數；不足一個 batch 的收尾也計入 |
| `futex_waits` | 發出了多少次 futex WAIT；包含可能立刻 EAGAIN 的呼叫 |
| `futex_wakes` | worker 的 wake 呼叫次數；不等於成功叫醒了幾個人，也不包含 Controller 的 state wake |
| `op_timeouts` | 完整操作期限到期後重試的次數；不能和單一切片的 `slice_timeouts` 混在一起 |
| `first_timeout_elapsed_ms` | 第一次操作逾時那一輪的實際耗時；不是整個 session 的耗時 |
| `sys_calls` | 寫統計時的 L0 包裝計數快照，時鐘讀取除外；不是 strace 統計的所有 kernel syscall |

worker 的 syscall 快照先於 DONE send、endpoint unmap 與最後的 control close。Controller 也在最後恢復 signal handler 之前寫快照。stdio 內部的檔案操作沒有因此變成逐一可注入的 L0 呼叫，不能把這個欄位稱為程序從啟動到退出的完整 syscall 總數。

`--profile correctness` 每筆產生完整 pattern，Consumer 驗 seq、len 與內容；`perf` 預先填好固定 buffer，每筆只改 seq 與需要的 timestamp，Consumer 只驗 seq 與 len。兩者使用相同的 worker 生命週期與 queue 路徑，但驗證成本不同，不能拿 correctness 的 throughput 直接當作 perf 數字比較。

流量選項也由同一份 worker 處理。`--rate R` 以開始時間加上已送筆數除以 R 算出固定的絕對時程，再用 `clock_nanosleep(TIMER_ABSTIME)` 等到該時刻；落後就直接前進並記 rate_lag，不把起點重設成現在。這避免每筆相對 sleep 的處理時間累積進排程，但不保證實際發送間隔完全均勻。

`--burst B --burst-gap-us G` 是每送完 B 筆插入 G 微秒間隔；兩角色的 delay 選項則在各自計數每滿 K 筆時延遲。若同時啟用 rate、burst 與 delay，延遲仍可能讓固定時程落後，不能把這些參數當成互相抵銷的精確速率保證。操作逾時則不同：它從當次等待開始計算，期限內的 EINTR 仍沿用原 deadline；完整逾時被記錄後，worker 才開始下一輪重試。

`measure` 則是整體 count 的子集合。messages 模式在 START 前把 `bench_phase` 設為 1；duration 模式先經 warmup 的 phase 0，再進入 phase 1，時間到改成 phase 2 並設 STOPPING。Consumer 每收一筆讀一次 phase，在觀察到切換時記時鐘；只有 phase 1 的資料進入 measure。這些時間是 worker 觀察到變化的時間，不是 Controller 寫欄位的精確瞬間。

```bash
build/c/release/ipc-c run --duration-s 2 --warmup-s 0.5 --profile perf --out-dir /tmp/shm-p4-duration
```

wall time 會包含啟動、warmup、量測、排空與回收，所以不應要求它恰好等於兩秒。要檢查量測區間，讀 Consumer 的 `measure.t_end_ns - measure.t_start_ns`，並一起看 measure.count 是否大於零。

## Latency 取樣點與 histogram

Producer 在 stage 前一刻把 monotonic timestamp 寫入 payload 的 bytes 8–15。Consumer 成功 peek 後、複製之前取時間，再用兩者差值記錄 latency。correctness 仍驗證 seq 與 pattern；timestamp 本來就會改變，不能拿它和固定的零 timestamp golden vector 逐 byte 相比。

一般 copy-until 介面把 claim／stage 或 peek／copy 包在函式內，worker 無法插入這些取樣點。[D001](../deviations.md) 因此只在 latency 開啟時展開原語；copy 仍保留私有 buffer 與 slot 之間的複製，queue 演算法與共享 ABI 都不改。

```bash
build/c/release/ipc-c run --messages 2003 --capacity 4 --batch 8 --api lease --notify cond --varlen --latency --out-dir /tmp/shm-p4-latency
```

只有 measure phase 的樣本進入 histogram。每份 histogram 預先配置 496 個 bucket，JSON 只輸出非零的 `[bucket_index, count]`。bucket 63 的下界是 960 ns，值 1000 ns 也落在同一 bucket，所以這份結果有量化誤差，不能把 bucket 下界說成每筆實際 latency。

`latency_hist_after_wait` 使用成功接收時取走的 futex-return 標記，範圍是全部 latency 樣本的子集合。這個標記包含 EAGAIN 等返回路徑，不能直接改名為「實際睡眠後」或「一定由某次 wake 喚醒」的樣本。時間差若為負，記為 0 並增加 `ts_negative`；不能在計算時讓無號下溢變成極大 latency。

## 怎樣重做驗證，怎樣限定結論

Phase 4 的四個 Gate 分別覆蓋一般 varlen、COND batch、duration perf 與 Producer 發布後 crash。依序執行，使用各自的輸出目錄：

```bash
build/c/release/ipc-c run --messages 100000 --varlen --out-dir /tmp/p4a
build/c/release/ipc-c run --messages 100000 --varlen --batch 8 --notify cond --out-dir /tmp/p4b
build/c/release/ipc-c run --duration-s 2 --warmup-s 0.5 --profile perf --out-dir /tmp/p4c
build/c/release/ipc-c run --messages 100000 --crash-at producer:AFTER_TAIL_PUBLISH:500 --out-dir /tmp/p4d
```

前三項預期退出碼 0，最後一項預期 2。預期 crash 的非零退出不是忽略失敗；報告仍要確認 abort reason、worker 的 signal 結果、資源回收與實際耗時。

針對本階段的有限回歸可以執行：

```bash
python3 -B -m unittest discover -s tests -p test_c_runtime.py -v
ctest --test-dir build/c/release --output-on-failure
ctest --test-dir build/c/asan --output-on-failure
ctest --test-dir build/c/tsan --output-on-failure -R '^U14$'
```

[test_c_runtime.py](../../tests/test_c_runtime.py) 會以真正的 `run` 啟動 fork＋exec worker，檢查小筆數、明確指定執行檔、batch 大於容量、latency、跨過 32-bit position／epoch、新 session、流控、watchdog、SIGINT 與故障注入。它也用一個先送 DONE 再 exit 7 的測試程序，確認 DONE 沒有蓋掉退出失敗。

[ctrl_runtime.c](../../c/tests/ctrl_runtime.c) 檢查 frame 的 little-endian bytes、長度 1／17／100／0、真正 EOF 與 peer 關閉後不因 SIGPIPE 終止。這是控制層單元測試，沒有替它跑完整 session。

[worker_start.c](../../c/tests/worker_start.c) 刻意在 ATTACHED 與 START 之間改成 DRAINING 或 STOPPING，固定 D004 的交錯，也拒絕不合法的 START type／code／arg。它 fork 後直接呼叫 worker 函式，沒有經過 exec；因此可證明啟動狀態分支，不能代替正式 Gate 的 fd 繼承與 exec 證據。

[state_failure.c](../../c/tests/state_failure.c) 只在該測試 executable 透過 link wrapper 令 wake 失敗，檢查兩個方向都曾嘗試、已發布的 state／epoch 保留，且 abort reason 仍正確。這是受控的錯誤路徑測試，不代表正常 Gate 曾在 Linux kernel 實際遇到相同的 wake 錯誤。

TSan 仍只跑 U14 的單一程序雙執行緒 queue，不能由這項通過推出完整三程序都經 TSan 驗證。Release、ASan／UBSan、有限故障注入與原有模型各提供不同證據；它們沒有窮舉所有排程，也沒有涵蓋任意記憶體毀損或所有硬體故障。

完整 scenario、syscall sweep、stress 與長時間 soak 是 Phase 5 的工作。這一階段不會把尚未建立的 `scripts/test_all.py` 當成已完成命令，也不把單一 crash 點通過說成全部 syscall 邊界都已掃描。

## 練習與答案

### 1. capacity 4、batch 8，Producer stage 四筆之後會卡住嗎？

<details>
<summary>答案與重跑方式</summary>

第五次 claim 會得到 WOULD_BLOCK，但 `wait_writable()` 先發布那四筆，Consumer 才能讀取並釋放。對稱地，Consumer 等下一批前會先釋放 deferred。重跑開頭十筆的命令，確認 count 與最終 head／tail 都為 10，再對照 wait 的入口。若任一端把 flush 移到等待之後，另一端就可能永遠看不到自己需要的進度。

</details>

### 2. Consumer 收到 START，state 卻是 DRAINING，要當成啟動失敗嗎？

<details>
<summary>答案與原始碼依據</summary>

不必。Producer 可能已先完成，Controller 也已收到 DONE。Consumer 在合法 START 後接受 DRAINING，仍要先讀完資料才得到 EOS。對照 `wait_start()` 與 D004；`worker_start.c` 刻意固定這個順序。相反地，INIT、READY 或 STOPPED 不在允許集合裡。

</details>

### 3. Producer 送出 DONE，隨後 exit 7，Controller 可以回報 OK 嗎？

<details>
<summary>答案與檢查命令</summary>

不可以。DONE 表示資料面承諾，`wait4()` 才提供退出結果。Controller 應 abort，reason 為 WORKER_EXIT。執行 `python3 -B -m unittest discover -s tests -p test_c_runtime.py -v`，其中的 `test_done_does_not_hide_nonzero_exit` 專門檢查這個邊界。即使資料面已 STOPPED，也仍依 D002 處理退出失敗。

</details>

### 4. 發布 tail 之後 wake 失敗，直接重送同一筆可不可以？

<details>
<summary>答案與失敗路徑</summary>

不可以把 SYSTEM_ERROR 解讀成「完全沒有送出」。tail 可能已經可見，Consumer 也可能已讀取；再次送出會改變資料語意。完整 worker 把這種錯誤升為 FATAL，Controller abort session。這個專案沒有在 crash 後推算重送位置，也沒有 exactly-once 保證。對照 queue 的 flush 與 wait 的 notify 回傳順序。

</details>

### 5. session 0 注入 crash，後面兩個 session 正常，整體退出碼是多少？

<details>
<summary>答案與重跑方式</summary>

整體為 2。可以重跑本篇的 `--sessions 3` 命令；第一個 session 應 ABORTED，後兩個使用新 session 完成。檢查全部 session、worker count 與 Controller 的 fd 起訖值，不能只讀最後一列 OK 就把整次 run 判成成功。

</details>

### 6. after-wait histogram 有樣本，能證明那一筆曾在 kernel 睡眠嗎？

<details>
<summary>答案與統計依據</summary>

不能。標記表示之前的 futex 呼叫曾經返回，也可能是 epoch 不符而立刻 EAGAIN。應連同 `futex_waits`、`futex_eagain`、切片與工作負載解讀。它適合分開觀察等待路徑附近的樣本，沒有替每筆建立排程與喚醒因果追蹤。

</details>

## 面試時可以從哪裡展開

先拿十筆的小輸入說清楚 claim、stage、flush 與 head／tail 的所有權，再接到 PRODUCER_DONE 為什麼先於 DRAINING。接著選一個反例：DONE 後 exit 7，或 Consumer 延後收到 START。這能把 atomic 的資料發布、跨程序控制訊息與程序退出結果分開說明。

被追問保證範圍時，交代正常結束的 count 等式、abort 的停止與回收，以及沒有 crash delivery 保證。談量測則指出 profile、bench phase、取樣點與統計快照；某份本機結果只支持當次命令與條件，不代表已經證明效能優勢或所有排程都正確。可重跑命令與對應報告，才是展示這些判斷的依據。
