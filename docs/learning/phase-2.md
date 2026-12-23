# Phase 2：把 C 共享記憶體核心做成可檢查的介面

Phase 1 把等待與發布順序拆成狀態，找出錯誤交錯。Phase 2 開始面對真正的 C 物件、位元組位置、檔案描述元與 mapping：兩端怎樣指向同一個 ring，誰可以使用某個 slot，以及遇到不可信欄位時要在哪裡停止。

本階段對應 [PLAN §5、§6、§11.1、§11.4、§12.2、§13.2](../PLAN.md)。先讀懂一筆訊息從 claim 到 release 的路徑，再回頭看 memfd 與 attach。這樣比較容易分清楚「承載資料的資源」與「決定資料何時可見的協定」。

## 目前能做什麼

核心提供兩種 region 來源：sealed memfd，以及呼叫端提供、已初始化的記憶體。兩種來源最後都交給相同的 endpoint 與 queue 程式碼。資料介面包含 lease、staging、copy send/receive，還有 state 與共享欄位的檢查。

Phase 2 的 `notify_not_empty()`、`notify_not_full()` 是空函式，`ipc_session_set_state()` 只發布 state。`wait_readable()`、`wait_writable()` 與 deadline API 會在 Phase 3 實作。因此這一階段可以在收到 `WOULD_BLOCK` 後由測試程式繼續輪詢，但不能把它說成已經有完整的阻塞等待協定。

能力探測會另外呼叫 Linux futex，確認環境的 shared WAIT/WAKE 行為。那個探測程式與 queue 的等待介面不同；探測通過不表示 Phase 3 已完成。

## 原子操作也要核對編譯結果

`flush` 依 notify mode 選擇發布順序：POLL／ALWAYS 使用 release，COND 使用 seq_cst。這裡以兩個分支，各自傳入常數 `memory_order`。若先把順序放進執行期變數再呼叫 atomic store，GCC 可能直接採用 seq_cst；[GCC 官方說明](https://gcc.gnu.org/onlinedocs/gcc/_005f_005fatomic-Builtins.html)列出了這項處理方式。

本機 GCC 15.2 的 Release 反組譯也確認了差別：使用執行期參數的版本只有 `xchg`；改成常數分支後，非 COND 的 tail 發布使用 `mov`，COND 分支保留 `xchg`。這是本機指令檢查，沒有據此聲稱任何吞吐量改善，也不能把單條指令當成完整的 C 記憶體模型證明。重點是讓實作路徑與規格的選擇對得上。

## 先建置，再選一個小測試追讀

以下命令在專案根目錄的 WSL/Linux 執行。三個 preset 分開產生執行檔，不會互相覆寫：

```bash
python3 -B scripts/build_all.py --engine c --preset release,asan,tsan
ctest --test-dir build/c/release --output-on-failure
ctest --test-dir build/c/asan --output-on-failure
ctest --test-dir build/c/tsan --output-on-failure -R '^U14$'
```

`release` 使用 `-O3 -DNDEBUG -g`；`asan` 同時使用 AddressSanitizer 與 UndefinedBehaviorSanitizer；`tsan` 檢查同一程序內的雙執行緒 queue 測試。共同警告包含 `-Wall -Wextra -Wshadow -Wconversion -Werror`，所以建置失敗也可能是型別轉換或陰影變數，不要直接關掉警告。

需要停下來追一項行為時，可以直接執行對應的 unit case：

```bash
build/c/release/ipc-unit U9
build/c/asan/ipc-unit U10
```

`U9` 觀察 stage 與 defer 何時對另一端可見；`U10` 刻意竄改 slot 與位置欄位，檢查核心是否先拒絕異常，再決定位址或複製長度。各測試使用一般條件判斷回報失敗，沒有依賴會被 `-DNDEBUG` 移除的 `assert()`。

完整 Gate 還包含：

```bash
build/c/asan/ipc-c selftest corrupt --seed 1 --iters 200000
build/c/release/ipc-c probe --json
build/c/release/ipc-c selftest pattern --seed 1 --seq 0 --max-payload 64
```

最後一個 pattern 命令的規格預期是 `len=64 fnv=183dda66b882c1ec`，可與 `python3 scripts/ipc_pattern.py --seed 1 --seq 0 --max-payload 64` 對照。這個值來自固定 golden vector，並不是以某次 C 程式的輸出去反推正確答案。階段完成狀態以 [PROGRESS.md](../../PROGRESS.md) 與該次驗收報告為準。

## 從一個容量為 4 的 ring 開始

考慮 `capacity=4`、`max_payload=64`、`initial_position=0`，兩端都已在 READY 時 attach，接著由 session 發布 RUNNING。這與 [U9 的 fixture](../../c/tests/unit.c) 相同。

每個 slot 有 16 bytes 的 metadata，加上最多 64 bytes payload，再向上對齊 64 bytes：

```text
slot_stride = align_up(16 + 64, 64) = 128
total_bytes = 4096 + 4 × 128 = 4608
```

position 是持續增加的 64-bit 計數；slot index 才是 `position & (capacity - 1)`。position 4 會使用 index 0，但它不是 position 0 的同一筆訊息。`slot.sequence` 要保存完整 position，讓 Consumer 能辨別這一格是不是自己預期的那一代資料。

目前不處理 64-bit position 繞回。U5 除了從零開始，還從 `2^32 - 5` 送收 10,000 筆，檢查程式沒有把 position 或位移偷偷截成 32-bit。這和宣稱已處理 `2^64` 次後的 wraparound 是兩件事。

### Producer：拿到格子，不等於發布訊息

[queue.c](../../c/src/queue.c) 的 Producer 路徑如下：

| 呼叫 | 這一步做什麼 | 對端此時能否讀到新訊息 |
|---|---|---|
| `ipc_send_claim()` | 讀 state，再讀一次 head；確認空間與 lease 狀態後交出 payload 指標 | 尚未發布 |
| 呼叫端寫 payload | 將內容寫入取得的格子 | 尚未發布 |
| `ipc_send_stage(len)` | 驗證長度，填 sequence、length、reserved；增加 staged | 尚未發布 |
| `ipc_send_flush()` | 將累積範圍寫入共享 tail，更新私有 tail_local、清 staged | Consumer 可透過 acquire 觀察已發布範圍 |

`ipc_send_commit(len)` 只是先 stage，成功後再 flush。Copy 介面 `ipc_try_send()` 也是先 claim，再 memcpy，最後 commit；它沒有另外一套發布方式。

U9 先寫入並 stage 數值 `0、1、2`。此時三筆 slot 的內容已在記憶體裡，Producer 私有的 staged 已是 3，但共享 tail 仍是 0。Consumer 的 `peek` 會得到 `WOULD_BLOCK`。呼叫一次 flush 後，共享 tail 成為 3，Consumer 才依序收到這三筆。

這是 staging 的目的：可以先準備多筆資料，再以一次 tail store 發布整批。讀者不能靠掃描 slot 判斷哪些資料已完成，必須尊重 tail 所界定的範圍。

### Consumer：讀完格子，不等於釋放空間

Consumer 有一組對稱但不同的私有狀態：

| 呼叫 | 這一步做什麼 | Producer 此時能否重用格子 |
|---|---|---|
| `ipc_recv_peek()` | 先讀 state，再讀 tail；檢查 sequence、length、reserved 後交出 payload 指標 | 還不能重用 |
| 呼叫端讀取或複製 payload | 使用這次已驗證的長度 | 還不能重用 |
| `ipc_recv_defer()` | 增加 deferred，結束這次 read lease | 共享 head 尚未改變 |
| `ipc_recv_flush()` | 以共享 head 發布已讀完的範圍，更新 head_local、清 deferred | Producer 可透過 acquire 觀察已釋放空間 |

`ipc_recv_release()` 是 defer 成功後接著 flush。名稱不同是為了分清楚：Producer 發布可讀資料，Consumer 發布可重用空間。

U9 的另一段先把 ring 填滿四筆，再讓 Consumer peek/defer 兩筆。雖然 Consumer 已處理兩筆，Producer 仍會得到 `WOULD_BLOCK`。直到 Consumer 呼叫 `ipc_recv_flush()`，head 才往前推兩格，Producer 下一次 claim 才能成功。

## Lease 的有效期限與錯誤路徑

取得 lease 後，endpoint 會記錄 `claimed` 或 `peeked`。這些旗標是私有狀態，防止同一個 endpoint 同時交出多個尚未結束的 lease。

- 未 claim 就 stage，或已 claim 又再次 claim，回傳 `INVALID_STATE`。
- claim 尚未結束時 flush，回傳 `INVALID_STATE`，避免發布還在寫的格子。
- stage 的長度無效時，lease 仍然有效。呼叫端可以改用合法長度，或 cancel。
- `ipc_send_cancel()` 取消目前 write lease，不推進 tail；下次 claim 仍可取得同一格。
- `ipc_recv_unpeek()` 取消目前 read lease，不推進 head，也不消耗訊息。

這些路徑由 U7 檢查。lease 交出的指標在 stage/cancel 或 defer/unpeek 之後就不能繼續當作該次 lease 使用；即使位址看起來沒變，格子的所有權也已改變。

Lease 指標直接指向共享區。若對端可能任意改寫內容，呼叫端應先將 payload 複製到自己的 buffer，再做解析。核心可以限制位址與長度，無法替呼叫端保證解析過程中的共享 payload 不被更動。

### 接收 buffer 太小，為什麼訊息還在？

`ipc_try_recv()` 先呼叫 peek，把已檢查的 payload 指標與 length 留在區域變數。若 length 大於呼叫端的 capacity，就呼叫 unpeek，再回傳 `INVALID_ARGUMENT`。這條路徑沒有 defer，也沒有發布新的 head。

因此呼叫端可以換較大的 buffer 重試同一筆訊息。U6 會驗證 queue 沒有因為接收空間不足而消耗資料。實際 memcpy 使用區域變數 `length`，不會在檢查之後又重讀一次共享的 `slot.length`。

## 兩個方向的 release/acquire

共享 slot 的 metadata 與 payload 不是 atomic。正確性依靠兩個發布方向：

```text
Producer 寫 payload / metadata
  → tail.store(release)
  → Consumer tail.load(acquire)
  → Consumer 讀 payload / metadata

Consumer 讀完 payload
  → head.store(release)
  → Producer head.load(acquire)
  → Producer 重用 slot
```

第一個方向讓 Consumer 在看見發布位置後，能讀取先前完成的 slot 寫入。第二個方向保護重用：Producer 不能在 Consumer 還沒讀完時覆寫同一格。

`COND` 模式的 head/tail 發布會使用 `seq_cst`，配合 Phase 1 已檢查的條件通知協定。不過本階段尚未接入 waiters 與 wake，不能只看見 `seq_cst` 就認為完整 COND 等待已實作。

slot metadata 在接收時透過 volatile 欄位存取，限制這次操作中只取得一次 sequence、length 與 reserved。volatile 沒有代替 atomic，也沒有建立上述 happens-before；跨執行緒的可見順序仍來自 head/tail 的 release/acquire。

## state 必須先於 tail 讀取

`ipc_recv_peek()` 的順序延續 Phase 1 的 EOS 結論：先保存 state，再讀 tail。若沒有可讀訊息，只有這次保存的 state 是 DRAINING 才回傳 `END_OF_STREAM`。

這樣安排是為了避免「先讀到舊 tail，再讀到新的 DRAINING」，造成 Consumer 漏掉最後一次發布。不能為了讓程式看起來簡短，把這兩次 load 對調。U8 檢查 state 矩陣；實際交錯的反例則可回看 [Phase 1](phase-1.md)。

| State | Producer claim | Consumer peek（空 ring） |
|---|---|---|
| INIT、READY | `INVALID_STATE` | `INVALID_STATE` |
| RUNNING | 有空間時 `OK` | `WOULD_BLOCK` |
| STOPPING | `SHUTTING_DOWN` | `WOULD_BLOCK` |
| DRAINING | `SHUTTING_DOWN` | `END_OF_STREAM` |
| STOPPED | `SHUTTING_DOWN` | `INVALID_STATE` |
| ABORTED | `SESSION_ABORTED` | `SESSION_ABORTED` |

上表的 Producer 欄只描述 state 的條件；lease 重複取得、ring 已滿或共享欄位異常仍可能先後造成其他回傳。

`ipc_send_flush()` 不檢查 state。假設 Producer 已 stage 一筆，Controller 接著把 state 設成 STOPPING，這筆準備好的訊息仍需要發布。U8 會實際走過 stage → STOPPING → flush → DRAINING → 收完 → EOS 的順序。

## Header 是 ABI，不只是 C struct

[internal.h](../../c/src/internal.h) 的 header 固定 4096 bytes。magic 在 `0x000`，capacity 在 `0x020`，head 在 `0x100`，tail 在 `0x180`；slot 從 `0x1000` 開始。共享區沒有指標、動態容器或一般 mutex 物件。

固定 offset 的目的，是讓未來三種語言的程序依相同位元組解讀同一份記憶體。若 C 編譯器因 padding 或對齊安排產生不同 layout，程式即使在單一 C 程序裡能跑，跨語言時也會讀錯欄位。

[layout.c](../../c/src/layout.c) 因此在編譯時檢查每個 header 欄位的 offset、header 與 slot 大小、atomic 的大小與對齊、lock-free 條件。U1 再用可執行測試檢查 stride 與 total_bytes。

這些 `_Static_assert` 適合檢查編譯時已知的 ABI 條件；它們與拿 `assert()` 檢查不可信的執行期協定欄位不同。後者可能在 Release 被移除，所以 runtime 檢查必須以一般 if 回傳 Status。

## memfd 與 attach：先確認大小，再碰 ring

[session.c](../../c/src/session.c) 的建立順序是：

1. 檢查 config，算出 stride 與總大小。
2. 建立帶 CLOEXEC 與允許 sealing 的 memfd。
3. `ftruncate` 設定大小，再 `posix_fallocate` 配置 backing storage。
4. 加上 shrink、grow、seal 三項 seals。
5. 建立 `MAP_SHARED | MAP_POPULATE` mapping，產生 generation，初始化 header 與 atomics，最後發布 READY。

seal 限制的是來源檔案可以怎樣改變。禁止 shrink/grow 能避免對端把檔案縮短、讓原本的 mapping 存取遇到 SIGBUS；它沒有讓 payload 變成唯讀，也沒有讓所有共享內容都可信。這個 ring 需要兩端繼續寫資料，所以 attach 反而要拒絕帶 `F_SEAL_WRITE` 的來源。

[region.c](../../c/src/region.c) 的 fd attach 先檢查 seals 與來源大小，只映射 4096-byte header。它不能先相信 `total_bytes`，直接依共享值映射或走訪整個 ring。header 通過 magic、版本、generation、容量、payload、stride、總大小、flags、notify_mode 與 READY 狀態檢查後，才建立完整 mapping。

generation 是呼叫端預期的 16-byte session 識別。它讓 attach 能拒絕接到另一個 session 的來源，但不是驗證對方身分的密碼機制。對端若本來就有寫入權限，核心仍須持續檢查可變的位置與 slot metadata。

### 驗證後為什麼還要快取？

成功 attach 後，region 保存已驗證的 capacity、max_payload、slot_stride、flags、notify_mode 與 initial_position；endpoint 也保存指向 head/tail/state 等欄位的指標。後續位址計算只用這些私有副本。

如果先確認 `capacity=4`，後來計算 slot 位址時又去讀共享的 capacity，對端就可能在兩次讀取之間把它改成別的值。驗證前後使用了不同觀察，原本的檢查也就失去作用。U10 會在 attach 之後改壞共享的 layout 欄位，再確認核心仍依保存的數值操作。

可變欄位無法只在 attach 檢查一次。每次 claim 都會讀一次 head，計算 `used = tail_local + staged - head`，確認它落在允許範圍；每次 peek 都讀一次 tail，確認 available 沒有超出 `capacity - deferred`。這些檢查要在計算 slot 位址之前完成。

## 誰負責關閉哪個資源？

| 建立方式 | 這個物件持有什麼 | 關閉時做什麼 |
|---|---|---|
| `ipc_session_create()` | creator 的 memfd 與完整 mapping | destroy 解除自己的 mapping，關閉自己的 fd，再釋放物件 |
| `ipc_endpoint_open_fd()` | 新建立的 endpoint mapping；fd 是借用參數 | close 解除 endpoint 自己的 mapping，不關閉呼叫端 fd |
| `ipc_endpoint_open_mem()` | 借用呼叫端的記憶體 | close 只釋放 endpoint，不 free 或 munmap 呼叫端記憶體 |

`ipc_endpoint_open_mem()` 的來源需至少 64-byte 對齊，大小與 layout 公式相符，且在 endpoint 使用期間保持有效。測試使用 `aligned_alloc` 建立這種來源，讓 queue 邏輯可以獨立於 memfd 系統呼叫測試；這不會讓一般 heap 自動變成跨程序共享區。

每個 role 以 compare-exchange 將附著旗標由 0 改成 1。第二個 Producer 或 Consumer 會得到 `INVALID_STATE`。endpoint close 不把旗標改回零，因為這個 generation 沒有提供 crash 後重附著與原地修復；U3 會檢查 close 後仍不能重新取得同一角色。

錯誤路徑也要遵守相同歸屬。header 驗證失敗時，fd attach 解除暫時的 header mapping；完整 mapping 建立後若後續 attach 失敗，就解除該 endpoint mapping。呼叫端原本持有的 memfd 不會因此被關閉。

## 系統呼叫集中在 L0 的用途

[sys.c](../../c/src/sys.c) 封裝 memfd、fcntl、mapping、程序、futex 與 affinity 等操作。核心其他模組透過 `ipc_sys_*` 呼叫它們。每次包裝入口先更新 syscall 計數，時鐘讀取不計入。

這讓後續 syscall 故障注入有穩定的計數位置，也讓資源歸屬比較容易核對。但此階段只是建立包裝與計數，尚未等同於 Phase 5 的 syscall 掃描或完整 crash 注入驗證。

## probe 怎樣確認跨程序能力

[probe.c](../../c/src/probe.c) 使用獨立的探測欄位，不會把一輪 queue 傳輸包裝成能力測試。最值得追的是 `probe_fork_exec()`：

1. 建立帶 CLOEXEC 的控制 socket pair，fork 後兩邊各自關閉不用的 socket 端。
2. 子程序只清除指定 memfd 與控制通道的 CLOEXEC，透過 `/proc/self/exe` 重新執行同一個程式的內部 `probe-child` 分支。
3. exec 後的子程序重新映射繼承的 memfd，發布 32-bit、64-bit atomic 值，再用控制通道回報就緒。
4. 父程序 acquire 讀取兩個值，檢查它們來自同一份共享 backing storage；這不是只靠 fork 繼承舊虛擬位址的測試。
5. 子程序進入 shared futex WAIT。父程序要求 WAKE 的回傳值確實為 1，再確認子程序的回覆與正常退出，避免把發生在入睡前、沒有叫醒任何人的 wake 當成成功。

JSON 的 `required` 將這些條件分開列出，包括 `fork_exec_shared_atomic32`、`fork_exec_shared_atomic64`、`atomic32_lock_free`、`atomic64_lock_free` 與 `shared_futex_wait_wake`。`futex_eagain`、`futex_timeout` 分別檢查值不符與期限到期的預期錯誤；`details` 中有 errno 不一定表示探測失敗，仍要對照該項目的預期與布林結果。

affinity 檢查先取得目前允許的 CPU 集合，選其中一顆實際設定並讀回核對，結束前恢復原集合。`optional.futex_waitv` 與必要條件分開；本階段沒有把它拿來建置 fan-in。`syscall_count` 是當次流程的觀察值，會受等待時序影響，不是固定的正確答案。

probe 通過的意義，是這台機器上這些具體操作已成功執行。它沒有證明任意 shared-memory 演算法都正確，也沒有取代 release/acquire 的推理、queue 的雙執行緒測試或 Phase 1 的有限狀態窮舉。

## 竄改測試在檢查什麼

`selftest corrupt` 在呼叫端記憶體建立容量 8、payload 64、已發布 5 筆的影像。每輪都先還原原始影像，再交替兩種方式：attach 前改動 1–8 bytes，或先 attach 並進入 RUNNING 後再改動。對已成功建立的 Consumer 與 Producer，分別最多執行 32 次非阻塞操作。

它檢查 Status 是否合法、接收長度是否超過 buffer、buffer 邊界 canary 是否被改動，以及 ASan/UBSan 能否發現越界或未定義行為。這是有限步數、固定 seed 的竄改樣本，不是所有位元組影像或所有惡意並行寫入的窮舉。它只在讀之前或讀之後改，所以漏掉了一個「讀的過程中被改」的錯誤，見[檢查過的數字，用的時候被改掉了](double-fetch.md)。

合成影像中的 tail 已是 5，但重新建立的 Producer 私有位置仍依 initial_position 初始化。測試沒有宣稱 Producer 能從這種舊影像合法續送；它可以回傳 `PROTOCOL_ERROR`。這裡檢查的是拒絕與安全邊界，不能拿接收或送出呼叫次數當成完整吞吐量。

## 用測試找出自己漏看的條件

| 測試 | 最值得追的條件 |
|---|---|
| U1、U2 | layout 算法、header 各欄拒絕條件、短來源與 seals |
| U3 | 一個 generation 每個 role 只附著一次 |
| U4、U5 | 滿/空、slot 重用、跨越 32-bit 邊界 |
| U6、U7 | 參數失敗不消耗訊息，lease 的取得與結束 |
| U8、U9 | state 與 EOS、staged/deferred 發布時機 |
| U10、U13 | 竄改共享欄位時仍先限制範圍與複製長度 |
| U14 | 同一 mapping 的雙執行緒 poll 傳輸與 batch 8 |
| U16 | C 與 Python 使用相同 golden vectors 與 histogram 定義 |

U14 的目標是讓兩個執行緒以真實 C atomics 交換資料，再用 TSan 檢查這個執行範圍內的 race。它不是跨程序 TSan 測試，也沒有完整涵蓋所有可能排程。若 sanitizer 在啟動時就因環境限制失敗，應先辨認它是否真的執行到測試；不能把「沒有看到 race 訊息」直接當作通過。

## 練習與答案

### 1. 已經 stage 三筆，Consumer 為什麼還讀不到？

<details>
<summary>答案與檢查方式</summary>

stage 只完成 slot 與私有 staged 計數，沒有發布共享 tail。執行 `ipc-unit U9`，追 `stage_word()`、`ipc_send_stage()` 與第一次 `ipc_recv_peek()`；接著比較 flush 前後的 tail。

</details>

### 2. Consumer 已 defer 兩筆，Producer 為什麼還是滿的？

<details>
<summary>答案與檢查方式</summary>

defer 只推進 Consumer 私有的待釋放範圍。共享 head 要等 `ipc_recv_flush()` 才更新；Producer 只能根據已發布的 head 重用空間。U9 的第二段就是這個情境。

</details>

### 3. 接收 buffer 太小時，為什麼不直接 release 再回錯？

<details>
<summary>答案與檢查方式</summary>

release 會消耗訊息，呼叫端換大 buffer 後就無法再收同一筆。copy receive 先 unpeek，保留 queue 狀態，再回 `INVALID_ARGUMENT`。對照 `ipc_try_recv()` 與 U6。

</details>

### 4. header 已驗證，為什麼不能在每次操作時重新讀 capacity？

<details>
<summary>答案與檢查方式</summary>

驗證過的值與後來讀到的值可能不同，尤其對端本來就能寫共享區。slot 位址與迴圈範圍必須依私有 cache 或當次已驗證的區域值計算。U10 會在 attach 後把共享 capacity 等欄位改壞，檢查後續操作是否仍受原本邊界限制。

</details>

### 5. 看到 tail 的 acquire，是否就能刪掉 head 的 acquire？

<details>
<summary>答案與檢查方式</summary>

不能。tail 方向保護發布與讀取；head 方向保護讀完後的重用。若只留下第一個方向，Producer 可能在 Consumer 尚未完成讀取時覆寫 slot。請把兩條 happens-before 各自從 payload 存取畫到發布欄位，再追到另一端。

</details>

### 6. endpoint close 為什麼不讓同 role 再 attach？

<details>
<summary>答案與檢查方式</summary>

role 旗標屬於整個 generation，本版沒有重新接手舊私有位置、修復舊 session 的協定。單純清零附著旗標會讓新 endpoint 以 initial_position 開始，卻面對已使用的共享位置。對照 U3 與 endpoint close 的實作。

</details>

## 怎麼說明這一階段

可以拿 U9 的數值例子說明：slot 內容、私有 staged、共享 tail 各代表什麼；再追到 Consumer 的 deferred 與共享 head，交代兩個方向的所有權交接。接著選 U10 的一個竄改值，說明在哪個 if 被拒絕，以及為什麼拒絕前還沒有走訪 ring 或執行不受限的 memcpy。

若被問「用了 lock-free atomic 是否代表整個 API 都 lock-free」，要先限定操作範圍。這裡的非阻塞 queue 資料路徑沒有加入 mutex 或 syscall，初始化與 attach 仍會配置資源、映射記憶體；之後的阻塞等待也不會因為核心使用 atomics 就成為 lock-free。

能拿出的證據包括：固定 ABI 的編譯期檢查、同一份 lease 核心支撐 copy/batch、Release 下仍存在的協定檢查、ASan/UBSan 的竄改測試、TSan 的雙執行緒測試，以及獨立的 Linux 能力 probe。這些證據各有範圍；它們尚未涵蓋未實作的 Controller、程序 crash、完整等待協定、C++／Rust 或跨語言互通。
