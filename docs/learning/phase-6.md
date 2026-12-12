# Phase 6：用 C++20 表達資源歸屬與共享記憶體協定

C++ 版沿用相同 ABI、workload 與驗收條件，核心另行實作。這一階段的重點不是把 C 的函式名稱換成 method，而是說清楚：誰擁有 fd 與 mapping、移動物件時誰接手、lease 解構會做什麼，以及這些動作有沒有改變發布與釋放的時機。

本階段分成 6a 核心、6b 等待、6c runtime。每一步先驗證對應功能，再接下一層。完成狀態以 [PROGRESS.md](../../PROGRESS.md) 與[本階段報告](../../reports/phase-6.json)為準；6a 的通過不能代表後面兩步已完成。

## 先定位幾個入口

| 檔案 | 讀取時要追的問題 |
|---|---|
| [ipc.hpp](../../cpp/include/ipc.hpp) | 哪些類別擁有資源，哪些只是借用？哪些操作回傳 Status？ |
| [layout.hpp](../../cpp/src/layout.hpp) | 純整數欄位如何維持固定 offset？atomic_ref 有哪些前提？ |
| [resources.cpp](../../cpp/src/resources.cpp) | 建立、驗證與清理各在哪裡發生？失敗時誰負責收尾？ |
| [queue.cpp](../../cpp/src/queue.cpp) | lease 的 method 如何走進唯一的 claim／stage／flush 路徑？ |
| [wait.cpp](../../cpp/src/wait.cpp) | waiter 的作用域如何包住 epoch、recheck 與 futex？ |
| [controller.cpp](../../cpp/src/controller.cpp) | child 何時成為必須回收的資源？done 與正常退出有何差別？ |
| [worker.cpp](../../cpp/src/worker.cpp) | fd 3、fd 4 如何變成 endpoint、控制訊息與統計？ |
| [system.cpp](../../cpp/src/system.cpp) | syscall 計數與 EINTR 處理的邊界在哪裡？ |
| [core.cpp](../../cpp/tests/core.cpp) | 哪些測試能區分自動清理、發布與釋放？ |
| [wait.cpp 測試](../../cpp/tests/wait.cpp) | 如何區分 epoch mismatch、實際 wake 與時間切片？ |

在專案根目錄的 WSL/Linux 執行：

```bash
python3 -B scripts/build_all.py --engine cpp --preset release,asan,tsan
ctest --test-dir build/cpp/release --output-on-failure
ctest --test-dir build/cpp/asan --output-on-failure
ctest --test-dir build/cpp/tsan --output-on-failure -R '^U14$'
build/cpp/asan/ipc-cpp selftest corrupt --seed 1 --iters 200000
build/cpp/release/ipc-cpp probe --json
```

6a 實際執行的輸出保存在 [6a captures](../../reports/phase-6/6a/build-log/result.json)：Release 與 ASan 各 13 個 CTest 通過，TSan 跑 U14。當時 U14 的兩個 POLL workload 分別使用 copy 與 batch 8，各傳一百萬筆，但兩個 endpoint 使用不同位址的 fd mapping。TSan 以虛擬位址辨識存取，不能據此認定它充分觀察到同一份 payload 的競爭；這個限制保留在 [6a summary](../../reports/phase-6/6a/summary.json)。

6b 已把 U14 改成兩個 endpoint 都借用 Session 的同一個位址，並擴成 POLL、ALWAYS、COND 各跑 batch 1 與 batch 8、每組一百萬筆。[6b 的 TSan 原始輸出](../../reports/phase-6/6b/ctest-tsan/stdout.bin)保留六組結果。Release 與 ASan 各 19 個 CTest、TSan 的 U14、ASan corrupt 200,000 次與 probe 均通過；這些對應 [6b summary](../../reports/phase-6/6b/summary.json)，來源則保存在各子階段的 `cpp-source.tar.gz`，可以還原當時的程式。

6c 加入 runtime 後，Release 與 ASan 各 22 個 CTest、TSan 的 U14、Python 103 個測試、ASan corrupt 200,000 次與 probe 均通過，見 [6c summary](../../reports/phase-6/6c/summary.json)。Python 的 103 包含共用腳本與既有 C 驗證，以及選擇 C++ binary 的 CLI／runtime 測試，不能全部當成 103 種 C++ queue 行為。最終完整 harness Gate 另有下文的四份結果；6a、6b、6c 的子階段快照都不代替它。

能力探測則另外 fork／exec 一個 child，透過繼承的 fd 映射同一塊記憶體。6a 的 [probe 輸出](../../reports/phase-6/6a/probe/stdout.bin)記錄九項必要條件全為 true，實際 `wake_count=1`。這證明該次 Linux／WSL 環境下的探測成功，不能代替之後的 queue 等待測試。

## 擁有資源，和借用資源，是兩個承諾

```mermaid
flowchart TD
    S[Session] --> F[UniqueFd<br/>一個 memfd]
    S --> SM[Mapping<br/>Controller 的映射]
    P[Producer] --> PE[unique_ptr Endpoint]
    C[Consumer] --> CE[unique_ptr Endpoint]
    PE --> PR[Region<br/>自己的映射或借用記憶體]
    CE --> CR[Region<br/>自己的映射或借用記憶體]
    SL[SendLease] -. 借用 .-> PE
    RL[RecvLease] -. 借用 .-> CE
```

圖中的實線表示擁有關係，虛線表示借用。`UniqueFd` 解構時關閉自己持有的 fd；移動後，原物件的 fd 變成 -1。`Mapping` 也會移交位址、大小與是否擁有映射的旗標，原物件留下空狀態。

`Region::open_fd` 不接管呼叫端的 fd。它只擁有自己建立的 mapping，所以呼叫者在 attach 成功後可以關閉原 fd，mapping 仍然有效。`Region::open_memory` 則借用呼叫者提供的位址，不負責 `free` 或 `munmap`；底層記憶體必須活得比 endpoint 久。

這些類別禁止複製。若允許兩個物件同時聲稱擁有同一個 fd，兩邊解構就可能關閉同一個號碼；而 Linux 可能已把這個號碼配給另一個資源，第二次 close 不一定只是無害的 EBADF。move-only 的目的，是讓「誰最後收尾」保持單一。

清理函式不能把每個 EINTR 都當成同一回事。Linux 的 close 遇到 EINTR 不重試，以免誤關重用後的 fd；wait4、poll 與 nanosleep 則依各自的期限規則處理。這些差異留在 L0，RAII 類別只呼叫對應包裝。

## 用一筆訊息追 SendLease 的生命週期

以下採 capacity 4、payload 64、initial_position 0 的推演。它用來解釋分支，不指定某次執行一定採取同樣排程。

1. `Producer::claim(lease)` 先檢查 owner 是否有效、輸出的 lease 是否為空，再進入 `detail::send_claim`。
2. 核心先 acquire 讀 state，確認 RUNNING；再以私有的 `tail_local + staged` 得到 position。
3. 只讀一次共享 head，計算已占用空間。超過 capacity 或 head 超過合法範圍時回 PROTOCOL_ERROR，尚未產生可寫 span。
4. 確認有空位後才設定 claimed，回傳該 slot payload 的位址。`SendLease` 保存 endpoint 指標與 payload 指標，不另外配置訊息。
5. `lease.stage(1)` 驗證長度，寫入 sequence、length 與 reserved，增加 staged，解除 claimed。成功後 lease 清成空狀態。
6. `Producer::flush()` 才把 tail 發布到共享欄位。Consumer 在 tail 更新前仍看不到這筆 staged 資料。

`stage(0)` 失敗時，lease 仍有效。這讓呼叫者可以更正長度，或選擇 cancel；不會因一次參數錯誤就失去手上的 claim。

若有效的 SendLease 直接離開作用域，解構函式只做 cancel，不寫 tail。這與「呼叫端忘了 commit，就幫它把資料送出去」不同：尚未完成的內容不應因清理而變成已發布資料。U7 會丟棄一個 claim，再確認下一次 claim 仍能取得相同位置。

`commit(length)` 是 stage 加 flush。stage 成功後，即使後面的通知回報錯誤，lease 也已失效，tail 可能已經發布；呼叫端不能把它當成從未送出而再送一次。這個保證邊界與 C 核心相同。

## RecvLease 解構後，為什麼 Producer 還可能看到 full

Consumer 的 peek 先讀 state、再讀 tail，檢查 sequence、length 與 reserved 各一次。成功後，lease 的 span 使用已驗證的區域 length，後續複製不再重新信任共享 length。

這個 span 仍指向共享記憶體。對不可信內容做解析前，應先複製到自己的 buffer；型別是 `span<const uint8_t>`，只代表本端不能經這個 span 寫入，不代表對端已無法修改 bytes。

有效 RecvLease 的解構函式呼叫 defer。它只增加 Consumer 私有的 deferred，沒有發布 head。直到 `flush_release()`，Producer 才能觀察到空間已歸還。

U7 的具體檢查是：先釋放第一筆，使共享 head 為 1；第二筆的 RecvLease 離開作用域後，`deferred_count()==1`，共享 head 仍為 1。再呼叫 `flush_release()`，head 才變成 2。只檢查資料有被讀到，無法區分這幾個時刻。

如果尚未準備消耗訊息，可以呼叫 `unpeek()`，讓同一筆仍留在原位置。`release()` 則是 defer 加 flush_release；它的發布時機是明確的 API 動作，不是 owner 解構的副作用。

## move 不會替借用者延長生命週期

Producer／Consumer 內部以 unique_ptr 持有 Endpoint。move-construct owner 只移交指標，Endpoint 的位址不變，因此先前建立的 lease 仍指向同一個 Endpoint。U7 以這條路徑檢查移動後的 commit 與 release。

但這不表示任何移動都安全。move-assign 會清掉 destination 原本持有的 Endpoint；若那個舊 Endpoint 還有 lease，舊 lease 就會失效。解構 owner 也有相同問題。這是借用 API 的前置條件，不能靠 move-only 自動解決。

解構順序也要算進去。若先宣告 lease，再 move-construct 一個新的 owner，新的 owner 會先解構。此時必須在它離開作用域前結束 lease，或把保存 owner 的容器先宣告。U7 使用先宣告的 optional 保存移動後的 owner，確保有效 lease 先清理。

C++ 在這裡依靠作用域、move-only 與明確的借用約定；它沒有在型別系統中證明 owner 一定比所有 lease 活得久。說明這個限制，比把 RAII 解釋成「永遠不會懸空」更準確。

測試證據也要分開。U1 與 U7 實際執行了資源的 move-construction，以及仍有 lease 時移動 owner 的路徑；各類別能否 move-assign，則有編譯期 type traits 檢查。這不等於已動態列舉每個類別所有 move-assignment 組合，不能把後者寫成測試完成項目。

## atomic_ref 沒有把 Header 變成另一份 ABI

[Header](../../cpp/src/layout.hpp) 仍是純整數與固定大小陣列的 standard-layout struct。`lifecycle_state`、head、tail、epoch、waiters 與 attached 等共享同步欄位，透過暫時建立的 atomic_ref 存取；atomic_ref 本身沒有存進 mapping。

offset、sizeof、alignof、lock-free 與 required_alignment 都在編譯期檢查。這些條件各有用途：offset 對應別的 process 要讀的位置；alignment 是 atomic_ref 的前提；lock-free 則避免共享同步暗中依賴只在本程序有效的鎖。

[D006](../deviations.md#d006atomic_ref-的適用欄位) 釐清了欄位範圍。slot metadata 保留普通寫入與單次讀取，payload 可見性仍由 tail 的 release／acquire 保護；slot 被釋放後的重用則由 head 的反方向 release／acquire 保護。atomic_ref 不是把所有欄位都改成 seq_cst，也不是免除 ownership 規則。

不可變 header 組態在 attach 時讀入區域值、驗證後快取。之後即使對端再改共享 capacity 或 stride，queue 仍使用自己的 Config 與 stride，避免一次檢查後又讀到不同的長度或位址計算參數。

這份程式以 x86-64 little-endian Linux 的共享映射與 lock-free atomic 為平台前提。ISO C++ 的單程序物件模型本身沒有完整定義跨程序共享映射；probe 與實際程序測試提供的是指定平台上的執行證據，不能改寫成任意作業系統與架構的通用證明。

`initialize_memory` 還有一個容易被原子操作掩蓋的前提：呼叫端必須獨占一塊大小正確、64-byte 對齊的 buffer，沒有其他 endpoint 正在使用它。函式先清零，再以 `construct_at` 建立 Header 與每個 SlotHeader；初始化 head、tail 後，最後 release 發布 READY。它不是拿一個任意 `void*` 強制轉型，就能取得合法且可同時重建的 C++ 物件。

`open_memory` 只驗證與借用，沒有重新建構 Header。用同一個位址跑雙執行緒測試時，底層記憶體先由 Session 建立物件，兩個 endpoint 才 attach；endpoint 與 lease 都必須在 Session 清理 mapping 前結束。換到獨立 worker 的 mmap，則仍需承認前述 Linux 平台前提。RAII 管理釋放時機，atomic_ref 管理欄位存取，兩者都不能取代這個物件生命週期約定。

## 從 empty 追到一次 COND 等待

以下用 capacity 2、head=tail=0、not_empty_epoch=7 的假設輸入，追 [wait_for](../../cpp/src/wait.cpp)；數字用來推演分支，不是某次測試的觀測值。Consumer 的第一次 `try_recv` 回 WOULD_BLOCK，`recv_until` 才進入 `wait_readable`。

```mermaid
sequenceDiagram
    participant C as Consumer
    participant H as 共享欄位
    participant P as Producer
    participant K as Linux futex
    C->>C: flush_release，再檢查 readable
    C->>H: waiters=1（seq_cst）
    C->>H: acquire 讀 epoch=7
    C->>H: seq_cst 重查 tail
    P->>H: 發布 tail，再檢查 waiters
    P->>H: epoch 加一
    P->>K: FUTEX_WAKE
    C->>K: FUTEX_WAIT(expected=7)
    K-->>C: EAGAIN，或已睡眠後被喚醒
    C->>H: waiters=0（release）
    C->>C: 重查 state 與 readable
```

圖中的 Producer／Consumer 是獨立執行者；呼叫箭頭沒有表示兩邊在同一個 call stack。若 Producer 在 Consumer 進入核心前完成發布，epoch 已變成 8，futex 會以 EAGAIN 拒絕睡眠。若 Consumer 已經睡下去，wake 才負責把它喚醒。兩條路都要回到 predicate，wake 本身沒有授予可讀資料。

`WaitRegistration` 把 COND 的 waiters 設定與清理放在同一個作用域。recheck 發現可讀、deadline 到期、控制 fd 斷線、futex 回錯，都會先經過解構把 waiters 清為 0。這個 RAII 類別管理的是協定中的暫時登記，與 `UniqueFd` 管理核心資源的用途不同。

`wait_for` 回 OK 也只表示值得重試 queue 操作。它的 ready 判斷會把 ABORTED、停止與違反範圍的共享數值交回 queue；下一次 `try_recv` 才把它解讀成 SESSION_ABORTED、END_OF_STREAM 或 PROTOCOL_ERROR。若把 OK 解釋成「下一個 slot 必定有效」，就繞過了真正的驗證。

等之前的 flush 也有具體用途。Producer 可能已 stage 兩筆，把自己看到的 capacity 2 用完，tail 卻尚未發布；若此時直接等 not-full，Consumer 仍看到 empty，兩邊就無法前進。U12 同時驗證 Producer 的自動 flush 與 Consumer 的自動 flush_release，涵蓋三個通知模式。

## deadline、控制 fd 與等待測試各檢查什麼

每次進 futex 前都重新讀 `CLOCK_MONOTONIC`，以 `min(wait_slice, deadline-now)` 決定相對 timeout；有 control fd 時，送進核心的單次等待切片也不超過 50 ms。這是等待參數上限，沒有保證執行緒在負載或主機暫停時一定能在 50 ms 內重新取得 CPU。EINTR、EAGAIN 與時間切片用完都不重設 operation deadline。POLL 不呼叫 futex，但仍每 1024 次迴圈檢查時間與控制狀態。

等待層只用 poll 觀察控制 fd 的 HUP／RDHUP／ERR，不讀取 frame。SOCK_SEQPACKET 上有可讀資料不代表 EOF，零長 record 也不能直接等同對端關閉。`wait_edges` 會先送一個一般 record 與一個零長 record，確認 queue 等待沒有偷走它們，再關閉 peer 檢查 PEER_LOST。

| 測試 | 判定重點 | 不能延伸成的結論 |
|---|---|---|
| U11 | empty 的 200 ms deadline，三模式均在規定範圍回 TIMEOUT | 系統負載下任何時間限制都一定準時 |
| U12 | 阻塞前發布 staged／deferred，三模式均能前進 | 所有應用程式自行組合的 batch 都正確 |
| U14 | 同位址雙執行緒；三模式、兩種 batch 各一百萬筆，供 TSan 檢查 | 跨程序生命週期已由 TSan 證明 |
| U15 | fork 的 ALWAYS／COND，各二十萬筆，PRE_WAIT 插入延遲，late_ready 與 slice_timeout 都為 0 | 覆蓋任意排程的完整形式證明 |
| U17 | 64 組固定輸入核對 adaptive spin 更新公式 | 已量出效能較好 |
| wait_edges | EINTR 不延長 deadline、spurious wake 後重查、控制 record 保留、固定 chaos 序列 | 可用增加 timeout 掩蓋通知缺陷 |
| state_wait | waiter 登記期間改變 state，兩個 epoch 都增加，後續 queue 回傳正確狀態 | 觀察到 waiters=1 就代表執行緒已停在核心中 |

`state_wait` 特別要分清楚「已進等待路徑」與「已在核心睡眠」。它觀察 syscall 計數與 COND 的登記旗標，轉狀態後允許 futex 以 EAGAIN 返回；這仍然是協定應該處理的交錯，不能把每次結果都描述成成功喚醒一個已睡眠的 thread。

U15 的 fork 測試沒有設定 control fd，wait_slice 為 5000 ms；這讓錯過通知較容易表現為明顯延遲，並要求 slice_timeouts 為 0。真正 worker 有 control fd，單次 futex 等待還會受 50 ms 控制檢查上限約束。兩種設定測的是不同邊界，不能把 U15 的 5000 ms 當成 runtime 的失聯檢查週期。

要重跑局部路徑，可在 WSL 的專案根目錄執行：

```bash
build/cpp/release/ipc-cpp-wait-tests U12
build/cpp/release/ipc-cpp-wait-tests U15
build/cpp/release/ipc-cpp-wait-tests wait_edges
build/cpp/release/ipc-cpp-wait-tests state_wait
```

## runtime 的資源邊界：done 之後還有什麼

[cli](../../cpp/src/cli.cpp) 先把文字參數轉成 Options 並拒絕無效組合，再選 Controller 或 worker。Controller 的 Child 擁有 pid、控制 fd、wait status 與 rusage；Session 擁有 memfd 與本端 mapping。fork 前已建立 argv 字串，child 只把控制 socket 與 memfd 接到 fd 3／4，再 exec worker，避免 child 在 fork 後進行一般 C++ 容器配置。

worker 以 `UniqueFd` 接管繼承的 fd，設定 parent-death signal，並核對 parent pid，縮小 parent 在設定 signal 前已消失的競爭窗口。它從 fd 4 attach 對應角色的 endpoint，驗證 generation 與組態，送 ATTACHED，再從 fd 3 接收 START。控制 frame 固定 16 bytes、little-endian；短、長、未知 type 或不合階段的 frame 都有明確失敗分支，不能只因 recv 有收到 bytes 就進入工作。

收到合法 START 後還要 acquire 讀 state。若 Producer 很快完成，Consumer 處理 START 時可能已看到 DRAINING，所以它必須接受這個合法進度並排空；Producer 不能在 DRAINING 開始生產。這是 [D004](../deviations.md#d004收到-start-時狀態可能已向前推進) 所保留的跨程序時序邊界。

Producer 完成最後一次 flush 才送 PRODUCER_DONE；Consumer 觀察 DRAINING 且 queue 為空，完成 release 後送 CONSUMER_DONE。Controller 不能到這裡就報成功：done 是通訊協定中的進度，後面還要確認控制 EOF、wait4 收到正常 exit 0，且無較晚的異常退出。STOPPED 因此仍可能在收尾期間轉 ABORTED，見 [D002](../deviations.md#d002stopped-後仍須驗證退出結果)。

Child 的解構會終止並回收尚未結束的子程序。這解決的是正常 C++ 控制流程與例外離開作用域時的收尾；Controller 被 SIGKILL 時不會執行解構，worker 需靠 parent-death signal 與控制連線斷開離開。介紹 RAII 時若沒有把 SIGKILL 分開，就會高估它能處理的 crash 範圍。

`Session::set_state` 先發布 state、增加兩個 epoch，再嘗試兩邊的 INT_MAX wake。第一邊 wake 失敗仍須試另一邊，而且不能回滾已可見的 state；`state_failure` 用 linker wrapper 讓第一個 wake 回 EIO，檢查第二個確實被呼叫、第一個 errno 被保留。回 SYSTEM_ERROR 表示通知失敗，不能解讀成共享狀態完全沒變。

6c 新增的三個 native 測試，分別固定不同的失敗邊界：

| 測試 | 固定的條件 | 要觀察的結果 |
|---|---|---|
| [control](../../cpp/tests/control.cpp) | frame 長度為 0、1、17、100；另外測 EOF 與 peer 關閉後送出 | 格式錯誤回 EPROTO，完整 frame 依 LE16 解碼，送出失敗不受 SIGPIPE 終止 |
| [worker_start](../../cpp/tests/worker_start.cpp) | fork 後直接呼叫 worker，固定 ATTACHED 與 START 之間的 state／frame | Consumer 接受 DRAINING、Producer 接受 STOPPING；未知 type、非零 code／arg、READY 與 Producer 的 DRAINING 都拒絕 |
| [state_failure](../../cpp/tests/state_failure.cpp) | 第一個 wake 回 EIO，第二個成功 | 兩端都嘗試通知，已發布狀態與 epoch 保留，錯誤回報第一個 errno |

`worker_start` 刻意不 exec，才有辦法穩定控制 START 前的狀態。真正的 fd 繼承與 exec 由下面的 run 及完整 harness 驗證。若只看測試名稱，而沒有分清楚固定了哪一段，就容易把局部證據說得太大。

## 實際跑過的四個 runtime 入口

6c 的初步 run 各自建立全新的 Controller／worker。前三個回 exit 0；注入 Producer SIGKILL 的命令預期回 exit 2，這個非零退出代表測試要求的 abort，不能由外層一律當作通過或失敗。

| 輸入 | 實際結果 | 命令紀錄 |
|---|---|---|
| copy、variable length、100,000 筆 | head=tail=100,000，兩個 worker 正常 exit 0 | [runtime-copy](../../reports/phase-6/6c/runtime-copy/result.json) |
| batch 8、COND、variable length、100,000 筆 | head=tail=100,000，兩個 worker 正常 exit 0 | [runtime-batch](../../reports/phase-6/6c/runtime-batch/result.json) |
| warmup 0.5 秒、measure 2 秒、perf profile | session OK，兩個 worker 正常退出；有獨立 measure 計數 | [runtime-duration](../../reports/phase-6/6c/runtime-duration/result.json) |
| Producer 在 AFTER_TAIL_PUBLISH:500 被殺 | session ABORTED、reason=1；Producer signal=9，Controller 回收程序並回 exit 2 | [runtime-crash](../../reports/phase-6/6c/runtime-crash/result.json) |

這四次 Controller 的 fd 起訖值都是 4。資料正確性、fd 平衡、程序退出與崩潰分類是不同檢查；初步 run 的保存檔也不含完整 harness 的外部程序存活觀察，後者仍需看 Gate record。duration run 只驗證暖機／量測階段與退出流程，沒有作 CPU 隔離或效能比較，不能拿這次數字宣稱 C++ 比 C 快。

以下可依序重跑相同輸入，輸出改放在學習用目錄，保留原始證據：

```bash
build/cpp/release/ipc-cpp run --messages 100000 --varlen --out-dir test-out/learning-cpp-copy
build/cpp/release/ipc-cpp run --messages 100000 --varlen --batch 8 --notify cond --out-dir test-out/learning-cpp-batch
build/cpp/release/ipc-cpp run --duration-s 2 --warmup-s 0.5 --profile perf --out-dir test-out/learning-cpp-duration
build/cpp/release/ipc-cpp run --messages 100000 --crash-at producer:AFTER_TAIL_PUBLISH:500 --out-dir test-out/learning-cpp-crash
```

最後一行應回 exit 2。先看 `controller.json` 的 result、abort_reason 與兩個 child 的 exit_kind，再看 worker 統計；不要在缺少 Producer 統計時臆測它已完成輸出。SIGKILL 不會讓 C++ 解構或一般錯誤路徑繼續執行，能用來確認回收的證據是 Controller 的 wait4 結果，以及 harness 另外保存的程序存活檢查。

## 如何核對它沒有連到 C 核心

只看 cpp 資料夾存在還不夠。6a 審查實際讀取了 `build/cpp/release/compile_commands.json` 與 `build.ninja`：當時八個 compilation entry 都來自 cpp，ipc-cpp 只連結自己的 core 與 selftest 靜態 library，沒有 c 來源或 c 核心 library。

這是當時建置圖的證據；後續加入等待與 runtime 後，仍須重新檢查最終三個 preset 的編譯與連結圖，並解析 C++ 的本地 include，確認它們留在 cpp 目錄。來源掃描另檢查 L0 以外的明確 Linux 呼叫、private futex flag 與 runtime assert；`sys::poll` 這類已限定到 L0 的呼叫是允許的。文字掃描沒有完整解析 C++，仍需結合實際建置圖與審查，不能把正規表示式當成完整的程式分析器。

6c 加入後，三個 preset 的 compilation database 都是 19 個 entry、16 個不同的 C++ translation unit；同一個 `control.cpp`、`worker.cpp` 會分別編入執行檔與測試，所以兩個數字不同。完整 Gate 結束後重新檢查，沒有發現對專案 C 核心的 include 或 library 相依；專案內的靜態 library 只有 `libipc-cpp-core.a` 與 `libipc-cpp-selftest.a`。建置圖雜湊會連同最終證據保存。使用 Linux／libc API 與連結另一個 IPC engine 的核心，是不同的依賴關係。

C 與 C++ 共用規格、向量與 Python 腳本，不等於可以共用另一個 engine 的核心。Python 測試重用相同驗收條件，測試時選 C++ binary，與 C++ include／link C library 是不同的依賴關係。相同 ABI 的靜態檢查與各自的程序測試，也還不是 C／C++ process 互通證據；互通 Gate 排在 Phase 7。

另一個檢查方向是確認沒有為了讓新實作過關而放寬既有驗收。以 `phase-5` tag 為基準，`c/`、`scripts/` 與 `tests/scenarios.json` 原本追蹤的 41 個檔案，在第一次完整 Gate 前逐檔相同；後來的 D007 只修改這個集合中的 `scripts/ipc_test_support.py`。C 程式、其他共用腳本與案例目錄仍須保持相同。另有 `tests/test_ipc_support.py` 補上 D007 測試，它原本就不在這 41 檔的選取中。報告會分別列出預期修改與未預期修改，不能在修過 harness 後繼續聲稱全部 bytes 未變。

## 一次真實失敗：worker 正常退出，soak 為何仍是 FAIL

第一次 300 秒 soak 在傳輸與排空後失敗。[原始 large／soak 命令](../../reports/phase-6/pre-soak-fix/gate-large-soak/result.json)的 exit 是 1；錯誤是 harness 在第 300 秒讀兩個 worker 的 `smaps_rollup` 時得到 ESRCH。當時 Controller 仍在寫報告，原本的取樣迴圈只看 Controller 是否還活著，因此把「Controller 尚未退出」誤當成「worker 仍可取樣」。

這個症狀至少要分清楚兩種可能：worker 因錯誤提早消失，或 worker 已照 duration 完成工作，取樣卻跨過截止。保存的 case record 顯示，兩邊 worker 都正常 exit 0，各完成 373,344,879 筆，head 與 tail 相等，verify 四項都是 0；10–290 秒各有 29 份樣本、fd 全為 4，也沒有殘留程序。這些紀錄支持第二個原因，但不會消除已發生的取樣錯誤，原始案例仍保留 FAIL。

[D007](../deviations.md#d007soak-取樣不跨越執行截止) 先記錄最小修正：以 harness 啟動時刻加 CLI 的 warmup 與 duration，作為取樣的保守截止。只有 `now < deadline` 才開始每十秒取樣；等於或超過截止後，交回既有退出、統計、fd 與程序回收檢查。harness 比 worker 更早開始計時，所以這個截止可能稍早於 worker 真正的最後一刻，但不會縮短 worker 的 300 秒 workload。

不能把修正寫成「ESRCH 一律忽略」。截止前發生 ESRCH，仍可能是 worker 提早死亡或取樣來源有問題，必須記錄 FAIL；也不能加重試、增加等待時間，讓取樣碰巧讀得到。固定時鐘的回歸要分開檢查截止前、恰好截止與截止後，並確認截止前的錯誤仍被保存。原本的最少樣本數、PSS 趨勢、fd 平衡與 timeout 判定都沒有改。

為了避免一份完整報告混用兩版驗證器，當時正在執行的 Release 主 Gate 主動以 SIGINT 停止，exit=-2，耗時 419.731 秒；它不是 PASS。原始兩批的 795 個檔案、來源 fingerprint、舊 harness 與錯誤輸出都保留在 [pre-soak-fix](../../reports/phase-6/pre-soak-fix/raw-manifest.json)，封存檔逐檔核對 SHA-256。修正後完整 Gate 以全新的 session 重跑，不沿用這兩批的完成案例。

6c 的 native 測試對應未改動的 C++ 來源快照，仍保留當時的 22／22／1 結果；原先 Python 103 項則是修正前的歷史結果。D007 補上七個固定時鐘測試後，[完整 Python discovery](../../reports/phase-6/final-python-tests/result.json) 實際執行 110 項、exit 0，沒有 skip。這些結果還要結合新 Gate 才能判定 Phase 6，不能只用單元測試替代五分鐘的 soak。

局部回歸也保留修正前後的差別。[修正前](../../reports/phase-6/soak-regression-before/result.json)只執行截止邊界那一個 method，等於與超過截止的兩個 subtest 失敗、exit 1；當時只保存工具合併輸出，沒有各自的 stdout／stderr 或完整測試來源快照。[修正後](../../reports/phase-6/soak-regression-after/result.json) 七個 method 全部通過，保存兩份來源快照與分開的原始輸出。這個證據格式的差別也留在報告，不能事後補成當時沒有取得的 raw capture。

## 另一批中斷：late_ready 失敗與 WSL OOM 要分開看

D007 修正後的主 Gate 有一筆 [seed 5 案例](../../reports/phase-6/host-oom/seed05-case.json)明確記錄 FAIL：Producer 的 late_ready 為 3、Consumer 為 5。這次程序 exit 0、傳輸 200,000 筆且 verify 為 0，仍不符合「late_ready 必須為 0」的案例條件。資料完整與存活測試不等於通知時序已通過，不能因為最後有讀完就忽略它。

稍後 WSL 無回應，kernel 記錄記憶體分配失敗與 OOM。保存的 [dmesg](../../reports/phase-6/host-oom/dmesg/result.json)顯示 swap 已用完，OOM killer 在 11:46:06 殺掉 PID 16009、名為 python 的程序，記錄 `anon-rss:7959424kB`；11:48 又出現檔案系統重新掛載與 journal 非正常關閉的紀錄。現有紀錄沒有證明這個 python 屬於本次 harness，也沒有把八次 late_ready 精確對應到 kernel 的記憶體壓力時段，因此不能宣稱已找到該案例失敗的充分原因。

使用者後來回覆「有，已結束」，確認當時另有高記憶體 Python 工作，目前已結束。這項資訊以 `USER_REPORTED` 另存於中斷紀錄，與 kernel 觀察分開：它補充了宿主負載的背景，但沒有以 PID 或 command line 對上 OOM victim 16009，也沒有證明八次 late_ready 各自的原因。

這批主 Gate 與同時執行的 soak 都沒有留下有效的 Linux Gate 結束碼：framework 的 `result.json` 是空檔，Windows 的 WSL 工具呼叫則回 exit 1。那個 1 不能拿來填進 Linux harness 的 exit 欄，也不能把不完整的 soak 當成跑滿 300 秒。[中斷紀錄](../../reports/phase-6/host-oom/interruption.json)把這兩層分開，另以 [744 檔 manifest](../../reports/phase-6/host-oom/raw-manifest.json)核對封存 bytes。原始空 `result.json` 留在 tar，抽出的歷史檔改名為 `result.incomplete.bin`，避免把空檔誤當成有效 JSON 結果。

環境恢復後，[單次 seed 5 重跑](../../reports/phase-6/host-oom/recheck-seed05/result.json)耗時 33.274 秒、exit 0，兩邊 late_ready 都為 0；seed、等待切片、workload 與驗收條件均與失敗那次相同，只有輸出目錄不同。它的 `complete_coverage=false`，代表只選取一個案例，不是完整 Gate；保存檔另外封存，也不加入最終 Gate 的通過數。

單獨一次通過只代表新環境下那一次成功，不能推翻舊 FAIL 或證明所有 lost wakeup 都不存在。後續 large／soak、syscall sweep 與主 Gate 採循序執行，完整結果另立紀錄；先前已完整通過的 ASan Gate 仍依原本的來源 fingerprint 驗證。這裡沒有因失敗而改 queue、通知演算法、late_ready 判定或 timeout。

之後一次獨立的 soak 又因 `Wsl/Service/E_UNEXPECTED` 中斷，當時三個 distro 都顯示 Stopped，WslService 仍為 Running。這次沒有新增已完成的失敗 case，Linux Gate exit 仍未知；[14 檔封存清單](../../reports/phase-6/host-reset/raw-manifest.json)保留已完成的 large case 與未完成 soak 的 bytes，不能把它說成另一個 queue FAIL。

[恢復紀錄](../../reports/phase-6/host-reset/recovery.json)保存了 `wsl.exe --shutdown` 的 exit 0、新 boot ID 與記憶體狀態。沒有改設定、登入資料、來源或驗收條件；重置後的 [C++ probe](../../reports/phase-6/host-reset/probe/result.json)九項必要能力仍為 true，實際 wake_count=1，optional futex_waitv 也為 true。probe 只證明該次平台能力檢查，完整 Gate 還要另跑。先前 OOM 是否造成後來的 WSL service 失敗，現有紀錄沒有建立這條因果關係。

## 完整 Gate，怎麼讀它的結果

最後四個完整 Gate 都以新的案例執行取得 PASS，沒有 FAIL 或 SKIPPED；主 Gate 包含完整 100 組 chaos seed。這些結果與先前的失敗、中斷及單次重跑分開記錄。

| Gate | 實際選取範圍 | 結果與命令退出碼 | 外層 capture 耗時 |
|---|---|---|---|
| [Release 主 Gate](../../reports/phase-6/gate-main/result.json) | smoke、scenario、crash、stress | 199 PASS、0 FAIL、0 SKIPPED；exit 0 | 3361.572 秒 |
| [ASan](../../reports/phase-6/gate-asan/result.json) | scenario、crash | 83 PASS、0 FAIL、0 SKIPPED；exit 0 | 73.034 秒 |
| [large／soak](../../reports/phase-6/gate-large-soak/result.json) | T033、T034 | 2 PASS、0 FAIL、0 SKIPPED；exit 0 | 303.297 秒 |
| [syscall sweep](../../reports/phase-6/gate-sweep/result.json) | T036，完整 mode／role／target 集合 | 外層 1 PASS，內部 859 次注入全過；exit 0 | 19.229 秒 |

四個 Gate 合計 285 次案例執行，加上 native CTest 的 22＋22＋1＝45 次，以及最終 Python 的 110 個 test method，總計 440 次。不同 preset 與 suite 會重複驗證部分行為，這個數字不表示 440 種互不重複的功能。TSan 的 U14 雖有六組 workload，仍算一個 CTest；859 個 syscall 注入、corrupt 的 200,000 次迭代、歷史 6a／6b、四個初步 runtime run、參考向量與單次 seed 5 重跑都另列，不重複加入 440。D007 的七個 method 已包含在 110 裡面。

外層 capture 耗時包含 harness 與報告處理，不是 queue 效能量測。ASan 的 83 個案例包含故障注入；被 SIGKILL 的 worker 無法完成正常的 sanitizer 收尾，所以不能把它說成每一個 crash worker 都通過了 leak shutdown 檢查。它與原生單元測試、正常結束的程序測試，以及獨立的 corrupt selftest，各自提供不同範圍的證據。Phase 6 依規格不執行 libFuzzer，這與「跑過而成功」是不同狀態。

重置環境後的 T034 實際執行 300.026 秒，兩邊各處理 426,062,188 筆，head=tail，verify 四項都是 0，程序存活檢查均為 false。兩邊各有 29 份樣本，範圍約為 10.009–290.010 秒；fd 固定為 4，PSS 為 735–743 KiB。這次沒有要求在 300 秒邊界上對已結束的 worker 取樣，其他退出、計數、PSS 趨勢與資源條件仍照原規則驗證。

PSS 的絕對值會隨程序映射與當時環境改變，不能拿這次 735–743 KiB 與先前某次的不同範圍相減，就宣稱發現或修好了 leak。此處只報告這次測試期間的樣本與既定趨勢判定；五分鐘沒有觸發判定，也不等於任意時間長度都不會成長。

syscall sweep 先各跑一次 ALWAYS 與 COND baseline，再依每個角色的 L0 計數 K 建立注入目標。這次六個 K 都沒有超過 600，因此各掃描 1 到 K+5，沒有使用較大 K 的等距取樣分支，也沒有用除錯參數縮小角色或 target。

| notify | Producer 的 K／注入數 | Consumer 的 K／注入數 | Controller 的 K／注入數 |
|---|---|---|---|
| ALWAYS | 221／226 | 373／378 | 76／81 |
| COND | 29／34 | 55／60 | 75／80 |

這六欄共 859 次注入，與 T036 的外層一個案例分開計數。wrapper 計數受到路徑與排程影響，注入目標可能在某次執行中未到達；exit 0 仍須檢查完整資料與正常回收，exit 2 須符合 abort，Controller 的 SIGKILL 則要確認 worker 消失。數量較多不能直接代表驗收較嚴格，也不能把 C 與 C++ 的 baseline 計數拿來當效能比較。

最終整理器另外比對選取的完整 case ID 集合、逐筆重驗保存的 record，並核對 sweep 的兩個模式、三個角色與每一個目標。只找到 `status=PASS` 字串，或只檢查 summary 的總數，都不足以證明執行了完整 Gate。整理時以 manifest 與逐檔 SHA-256 核對原始輸出，再確認受測來源與實作 commit 的 bytes 相同；歷史失敗與 partial recheck 保持自己的分類。這次沒有執行跨語言 process 互通或受控 benchmark，不能從上述結果延伸宣稱這兩項已通過。

## 對照現有測試回答問題

```bash
build/cpp/release/ipc-cpp-unit U7
build/cpp/release/ipc-cpp-unit U8
build/cpp/release/ipc-cpp-unit U10
```

**SendLease 的長度錯了，解構會發布半成品嗎？** 不會。invalid_argument 保留 claim，之後的解構走 cancel；沒有 tail store。可讀 `SendLease::stage`、`SendLease::cancel` 與 U7。

**RecvLease 離開作用域後，是否已把容量還給 Producer？** 不一定。它只 defer，還要 flush_release。U7 同時檢查 private deferred 與 shared head，不把兩者混成一個狀態。

**把仍有 lease 的 Producer 移到另一個物件後，lease 位址為什麼沒變？** Endpoint 在 unique_ptr 指向的配置中，move-construct 只移動 owner 指標。舊 owner 變空，新的 owner 必須保有該 Endpoint，直到 lease 結束。

**為什麼 attach 後改壞共享 stride，仍不應造成越界？** 因為 stride、capacity 與 payload 上限已快取在 Region。U10 的 attach 後組態竄改會走相同的公開傳送與接收路徑；安全邊界不是每次再讀一次已被改壞的 header。

**POLL 的 U14 通過後，可以直接宣稱 COND 不會 lost wakeup 嗎？** 不行。POLL 沒有驗證 waiter 登記、epoch、futex 與 recheck 的交錯。6b 用 COND 的 U14、U15 與等待邊界測試檢查實作，有限模型則檢查已建模的交錯；兩者的涵蓋範圍要分開說。

**把 `WaitRegistration` 的建構移到 recheck 之後，會怎樣？** Producer 可能在 Consumer 最後一次看到 empty 之後發布資料，卻讀到 waiters=0 而省略通知；Consumer 隨後登記並等在沒有新通知的 epoch。先登記、讀 epoch、再 recheck 的順序不能為了縮短旗標作用域而更動。核對 `wait_for` 與 Phase 1 的 COND 模型。

**futex 回 EINTR 後，重新給滿 200 ms timeout 是否合理？** 不合理。那會讓 signal storm 一直延後使用者給定的期限。`signal_deadline` 反覆送 SIGUSR1，要求 operation 仍在原本 200–400 ms 界線內回 TIMEOUT，並確認實際出現 futex_eintr。

**Consumer 的資料都正確、也送了 CONSUMER_DONE，Controller 為何仍可能 ABORT？** worker 可能在 done 之後因錯誤或 signal 異常退出。需把資料完整性、協定進度與程序退出分開驗證；對應 D002 與 harness 的 `validate_clean`，不能只查 worker count。
