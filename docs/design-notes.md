# 設計說明

這份文件說明系統怎麼組成、每個關鍵決定解決什麼問題，以及它不保證什麼。欄位、錯誤碼與參數的完整定義以 [PLAN](PLAN.md) 為準；照著程式一步步追，看 [Phase 帶讀](learning/README.md)。

## 1. 全貌

一個 Producer 程序把訊息交給一個 Consumer 程序。第三個程序 Controller 負責建立、啟動、收尾，但不碰訊息內容。

```mermaid
flowchart LR
    subgraph C[Controller]
        S[建立 memfd、啟動 worker、改狀態、回收]
    end
    subgraph M[sealed memfd]
        H[header：組態、state、head、tail、epoch、waiters]
        R[ring：capacity 個固定大小的 slot]
    end
    P[Producer] -->|寫 slot，發布 tail| M
    M -->|讀 slot，釋放 head| X[Consumer]
    C -->|state、喚醒| M
    C <-->|控制 socket| P
    C <-->|控制 socket| X
```

資料走共享記憶體，控制訊息走 socket，兩條路分開。搬資料本身只有記憶體讀寫；要等待對方、或要喚醒對方時才呼叫 futex。其中 ALWAYS 模式每次發布都會呼叫，見第 4 節。

同一份規格有兩套互不連結的實作：C11（`c/`）與 C++20（`cpp/`）。下面引用的函式以 C 版為主，C++ 版有對應的成員函式。

## 2. 共享記憶體的配置

### 2.1 Header 固定 4096 bytes

| 區域 | 誰寫 | 為什麼放這裡 |
|---|---|---|
| 0x000 起：magic、版本、generation、capacity、stride、模式 | 建立者寫一次，之後唯讀 | attach 時驗證並複製到私有記憶體，之後不再讀 |
| 0x080：`lifecycle_state`、`abort_reason`、`bench_phase` | 只有 Controller | 狀態只有一個寫入者，就沒有兩邊搶著改的問題 |
| 0x100：`head`　0x180：`tail` | 各自的 worker | 相隔 128 bytes，避免兩個核心為了不同的變數搶同一條 cache line（false sharing） |
| 0x200～0x2C0：兩組 epoch 與 waiters | 見第 4 節 | 各占一條 64 bytes 的 cache line |

每個欄位的 offset 都有編譯期檢查（`c/src/layout.c` 的 `CHECK_OFFSET`、`cpp/src/layout.hpp` 的 `IPC_CPP_OFFSET`）。它擋得住無意間的變動，擋不住兩邊對規格的理解不同；後者要靠[互通測試](learning/phase-7.md)。

### 2.2 為什麼用 memfd，不用有名字的 shm_open

有名字的共享記憶體要有人 `shm_unlink`。Controller 若在那之前當掉，名字就留在系統裡。memfd 沒有名字，最後一個 fd 和映射消失時，核心自動回收，**當機之後不需要清理程式**。

建立的順序不能換（`ipc_session_create`）：

1. `ftruncate` 設定大小。
2. `posix_fallocate` 立刻配置空間。不做的話，記憶體不足會延後到寫入時才以 SIGBUS 出現。
3. 加上 `F_SEAL_SHRINK`、`F_SEAL_GROW`、`F_SEAL_SEAL`。之後任何持有 fd 的程序都不能縮小檔案，對端也就不能用 truncate 讓你在讀取時收到 SIGBUS。

### 2.3 Attach 分兩段

`ipc_region_open_fd` 先檢查 seals 與檔案大小，只映射開頭的 4096 bytes，驗證全部的不變欄位，確定大小等於公式算出的值，才映射整塊。順序反過來的話，等於先相信一個還沒驗證過的大小。

generation 是每個 session 隨機產生的 16 bytes，經由命令列交給 worker。fd 接錯、或拿到上一輪的記憶體時，會在這裡被拒絕。

## 3. 資料路徑

### 3.1 一個寫入者，一個讀取者

`head` 與 `tail` 是只會增加的 64-bit 位置，用 `position & (capacity - 1)` 找到 slot。只有 Producer 寫 `tail`，只有 Consumer 寫 `head`，所以不需要 compare-and-swap，也不需要鎖。

64-bit 位置不處理溢位：每秒一億筆也要幾千年。常見的錯誤是不小心截成 32-bit，所以有 `--initial-position` 讓測試從 2³² 附近開始。

### 3.2 兩個方向都要 release／acquire

```
payload 寫入 → tail.store(release) → tail.load(acquire) → payload 讀取
payload 讀取 → head.store(release) → head.load(acquire) → slot 重複使用
```

第一條大家都記得。第二條比較容易漏：少了它，Producer 可能在 Consumer 還沒讀完時就覆寫同一格。

### 3.3 只有一條發布的路

送出是 `claim → stage → flush`，接收是 `peek → defer → flush_release`。zero-copy 直接用這三步；copy API 是 claim 之後 `memcpy` 再 commit；batch 是多次 stage 之後 flush 一次。

**為什麼不各寫一套？** 各寫一套時，最後一定有一套漏掉某個檢查。現在發布只發生在 `ipc_send_flush` 與 `ipc_recv_flush` 兩個地方。

### 3.4 結束的判斷要先讀狀態

Consumer 看到「佇列空了，而且狀態是 DRAINING」才算結束。`ipc_recv_peek` 一定**先讀 state，再讀 tail**。

反過來會漏訊息：先讀到 tail（空的），Producer 這時送出最後一筆並結束，Controller 把狀態改成 DRAINING，Consumer 才讀到 DRAINING，於是以為空了也結束了。模型檢查的 `eos_tail_then_state` 會印出這個過程。

## 4. 等待與喚醒

### 4.1 要避免的是什麼

Consumer 看佇列是空的，決定去睡；就在睡著之前，Producer 放了一筆並發出喚醒。喚醒時沒有人在睡，Consumer 接著睡著，再也沒有人叫它。這叫 lost wakeup。

futex 的用法是：睡之前先記下一個數字（epoch），睡的時候請核心「數字沒變才讓我睡」。發布的一方先把數字加一，再喚醒。

### 4.2 三種通知方式

| 模式 | 發布之後 | 適合 |
|---|---|---|
| POLL | 什麼都不做 | 延遲最重要，願意用滿一個核心 |
| ALWAYS | epoch 加一，一律喚醒 | 最容易證明正確，代價是每筆一次系統呼叫 |
| COND | 對方登記「要睡了」才喚醒 | 兩邊都要兼顧，但最難寫對 |

這台機器上三者的差距與原因，見 [Phase 8 帶讀](learning/phase-8.md)。

### 4.3 每一步為什麼不能少

等待的順序是（`wait_common`，`c/src/wait.c`）：

1. 先把自己手上還沒發布或釋放的東西送出去。
2. COND：登記 waiters = 1。
3. 讀 epoch。
4. 再檢查一次有沒有資料。
5. `futex_wait(epoch, 剛才讀到的值)`。

下面幾種改法，`model/check.py --all` 都實際執行過，也都印得出反例：

| 改壞的地方 | 變體 | 結果 |
|---|---|---|
| 等待前不先送出手上的東西 | `no_autoflush` | 兩邊互等 |
| 登記之後不再檢查 | `cond_no_recheck` | 睡著後沒人叫 |
| 先檢查，再讀 epoch | `always_epoch_after_recheck` | 睡著後沒人叫 |
| tail、head、waiters 用普通的寫入（TSO） | `cond_plain_store` | 兩邊都睡著 |

### 4.4 COND 為什麼需要 seq_cst

發布的一方是「寫 tail，再讀 waiters」；等待的一方是「寫 waiters，再讀 tail」。兩邊都是先寫自己的、再讀對方的。

x86 的 store 會先放進自己核心的 store buffer，稍後才讓別人看到，後面的 load 可以先執行。於是兩邊都可能讀到對方的舊值：一邊認為沒人在睡，一邊認為沒有資料。release／acquire 不禁止這種情況，所以這四個存取用 `seq_cst`。在 x86 上，多出來的成本在 store，它會編譯成 `xchg`。

### 4.5 等待為什麼切成 50 毫秒

worker 睡著時也要發現 Controller 已經不在，所以每次最多睡 50 毫秒，醒來檢查控制 socket。期限用絕對時間計算，切片與 signal 都不會把它延長。

**這個切片也會遮住錯誤。** 喚醒若送錯地方，50 毫秒後還是會醒，資料完全正確，只是變慢。所以核心測試另外用 5 秒的切片，互通測試則檢查等待是被叫醒還是逾時（[D010](deviations.md#d010互通另查兩端的-engine-與喚醒方式)）。50 毫秒是請求的上限，系統何時再讓它執行，使用者空間無法保證。

## 5. 資源由誰負責

| 資源 | 建立 | 釋放 | 出錯或被殺時 |
|---|---|---|---|
| memfd 與 Controller 的映射 | `ipc_session_create` | `ipc_session_destroy` | 程序結束時由核心回收 |
| worker 的映射 | attach 時 | endpoint 關閉時 | 同上 |
| worker 的 fd 4（memfd） | exec 繼承 | attach 成功後立刻關閉 | 同上 |
| 控制 socket | Controller 為每個 worker 各建一對 | 兩端各自關閉自己那一端 | 對方讀到 EOF，這就是死亡通知 |
| worker 程序 | `fork`、`exec` | Controller 用 `wait4` 回收 | Controller 死亡時由 `PR_SET_PDEATHSIG` 終止 |

三個容易出錯的地方：

- **先把 fd 複製到 10 號以上，再 `dup2` 到 3 和 4。** 原本的 fd 若剛好是 3 或 4，直接 `dup2` 會蓋掉另一個；來源與目的相同時，`dup2` 什麼都不做，`CLOEXEC` 也就還在，exec 之後 fd 會消失。
- **其他 fd 一律要有 `CLOEXEC`。** 甲 worker 若繼承了乙的 socket，乙死掉時那個 socket 仍然開著，Controller 等不到 EOF。
- **設定 `PR_SET_PDEATHSIG` 之後要再確認父程序。** 設定之前父程序可能已經死了，那個 signal 就不會來。worker 設完會比對 `getppid()` 和啟動時收到的 PID。

C 版中會取得多個資源的函式，失敗時都跳到同一個 `cleanup` 標籤，依取得的相反順序釋放。C++ 版由 `UniqueFd`、`Mapping`、`Session` 這些只能移動的型別負責，解構時釋放。lease 是借用，不能活得比 endpoint 久；這一點型別檢查不出來，寫在介面註解裡。

## 6. 出錯時會怎樣

原則只有一條：**這一輪作廢，開新的一輪，不修復。** 修復一塊當機時寫到一半的共享記憶體，要先能證明它停在哪一步；重新建立一塊新的，簡單而且可靠。

| 誰、在哪裡當掉 | 倖存者看到什麼 | 結果 |
|---|---|---|
| Producer，發布之前 | 那一格沒有發布，Consumer 看不到 | ABORTED |
| Producer，發布之後、喚醒之前 | Consumer 還在睡，由 Controller 的 abort 叫醒 | ABORTED |
| Consumer，任何位置 | 卡在滿佇列的 Producer 由 abort 叫醒 | ABORTED |
| Controller，任何位置 | 兩個 worker 由核心終止，記憶體自動回收 | 沒有殘留 |

Controller 從 socket 的 EOF 得知 worker 死亡，寫入原因、把狀態改成 ABORTED，兩個 epoch 都加一並喚醒所有人（不管有沒有登記），給 2 秒自行結束，還在的才用 SIGKILL，最後全部 `wait4`。

worker 就算已經回報完成，只要不是以 0 結束，整輪仍然算失敗。判定規則只有一條，測試才能對每個注入點寫出明確的預期。

這些行為由兩種注入驗證：在資料路徑的指定位置自殺，以及在第 N 次系統呼叫之前自殺。後者對三個角色、兩種通知模式逐一掃過（C 1,019 個、C++ 859 個注入點）。

## 7. 不相信對方

對端可能有 bug，也可能被攻破，共享記憶體的內容隨時會變。

- 每個共享欄位在一次操作中只讀一次，存進區域變數，檢查之後只用那個變數。讀兩次的話，檢查時是 64，使用時可能變成 4 GB（double fetch）。C 版用 `volatile`、C++ 版用 `atomic_ref` 讀，否則編譯器可以自己多讀一次（[實驗](learning/double-fetch.md)）。
- 迴圈上限、遮罩與複製長度，只來自私有副本或檢查過的變數。
- `tail - head` 超出範圍、slot 的序號不對、長度是 0 或太大，一律回報 `PROTOCOL_ERROR`。
- copy API 給不可信的對端用。zero-copy 拿到的指標，內容在你解析時仍可能被改寫，要先複製再解析。

**保證的是**不越界、不寫爆呼叫端的 buffer、不進入和輸入無關的無窮迴圈。**不保證**惡意的對端會讓你前進，也不保證內容是真的。

## 8. 每個主張的證據與界線

| 主張 | 證據 | 沒有涵蓋 |
|---|---|---|
| 等待協定在模型範圍內不會漏掉喚醒 | 25 個模型案例：正確的版本走遍 SC 與 TSO 的所有交錯，改壞的版本都找到反例 | 只有小參數；不含 futex 實作、signal 與切片；ARM 的弱順序 |
| 核心沒有資料競爭 | TSan 跑單一程序的兩條執行緒，三種模式各 100 萬筆 | 跨程序的 TSan 沒有跑 |
| 竄改內容不會越界 | ASan 下 20 萬輪竄改；C 版另跑 120 秒 fuzz | 短時間的 fuzz 不代表所有輸入 |
| 接上時只用檢查過的值 | 另一個程序同時改寫容量，約 9,000 萬次接上、連續五次都是 0；每個欄位在編出來的程式只有一條讀取指令 | 實驗只切換容量；指令只看過 GCC 15.2 |
| 任何一點當掉都能收乾淨 | 兩種注入，檢查程序、fd 與結果檔 | 掃的是系統呼叫邊界，不是每一道指令 |
| 長時間不漏資源 | 300 秒 soak，fd 不變、記憶體不持續成長 | 不是一般性的無洩漏證明 |
| 兩套實作理解一致 | [32 個互通案例](../reports/phase-7.json)，加上植入的配置錯誤 | 同一台 x86-64 機器、同一組編譯器 |
| 效能數字 | [24 次量測](../bench/report/report.md)，可由原始結果重生 | 一台 WSL2；不代表其他硬體，也不用來比較語言 |

## 9. 沒有做的事

- **不保證訊息送達，也不是 exactly-once。** 當掉的那一輪，送到哪裡算哪裡。
- **不支援多個 Producer 或 Consumer。** 那需要不同的演算法，不是把鎖加上去就好。
- **只支援 x86-64 little-endian Linux。** 移到弱順序的架構前，要先重做模型與測試。
- **阻塞的 API 不宣稱 lock-free。** 它會等待對方。POLL 模式的 try 操作不會進入 futex。
- **沒有和 pipe、Unix socket 比較過**，所以不能說它比較快。
