# Phase 1：用窮舉模型檢查等待協定

這一階段先處理一個問題：Producer 已經放入資料，Consumer 卻睡著不再醒來，應該從哪裡找原因？單靠重跑測試，通常只會得到「這次沒有發生」。Phase 1 把發布、登記等待、重新檢查與入睡拆成步驟，讓程式逐一探索它們能形成的狀態。

起點是 [PLAN §6.2、§7、§8.4、§16](../PLAN.md)。這裡實作的是 Python 協定模型，還沒有建立真正的共享記憶體、呼叫 Linux futex，或執行 C／C++／Rust engine。模型的用途是提早找出協定順序上的反例，讓後續三套實作有共同的檢查依據。

## 先理解一次等待要防什麼

想像 Consumer 做了下面兩件事：

```text
1. 讀 tail，發現 ring 是空的。
2. 進入等待。
```

Producer 可能就在這兩步之間發布資料並呼叫 wake。當時 Consumer 還沒有睡著，wake 沒有需要喚醒的對象。接著 Consumer 依先前「ring 是空的」這個觀察入睡。資料留在 ring 裡，卻沒有下一次通知能保證把它叫醒。

這是協定交錯的問題。增加 spin、加入重試或讓 timeout 定時叫醒，可能改變碰到問題的機率，也可能讓 Consumer 最後收到資料；它們沒有解釋原本那次 wake 為什麼失效。因此 [PLAN §16](../PLAN.md) 的模型刻意不放 timeout，避免依靠時間流逝把丟失喚醒掩蓋過去。

需要區分的有三件事：

| 事件 | 回答的問題 | 無法代替什麼 |
|---|---|---|
| 檢查 predicate | 依這次讀到的 state 與 tail，現在能否繼續收資料？ | 不保證從檢查到入睡之間沒有變化 |
| 比對 epoch | 從記下版本到準備入睡之間，通知版本是否改變？ | 不負責解讀 ring 內的訊息 |
| wake | 現在睡在這個 futex word 上的等待者是否應被叫醒？ | 不會保存一枚供未來入睡者使用的通知代幣 |

模型把 `futex_wait(word, expected)` 視為不可再拆的比較與入睡步驟：值相同就睡在該 word 上，值不同就繼續執行。這個原子性是模型的前提；它不等於把整段「檢查資料再入睡」都變成一個原子操作。

## 模型裡有哪些角色

模型沿用三個角色，以 P、C、K 區分。每個角色都有自己的 program counter，記錄接下來執行哪一步；共享變數則放在共同狀態中。

| 角色 | 要完成的事 | 何時必須等別人 |
|---|---|---|
| P：Producer | 依序產生 `0..M-1`，每累積 B 筆發布一次，最後 flush 並設 `p_done` | ring 滿時等 Consumer 釋放 slot |
| C：Consumer | 重複 peek、讀取、release，收到 END_OF_STREAM 才結束 | ring 空時等 Producer 發布，或 Controller 宣告排空 |
| K：Controller | 觀察到 `p_done` 後設 DRAINING，更新 epoch 並喚醒 Consumer | Producer 尚未完成時不能宣告排空 |

共享狀態包含 `state`、`head`、`tail`、兩個 epoch、兩個 waiters、slots 與 `p_done`。`tail_local`、`staged`、這次讀到的 epoch 等是角色的私有狀態。區分兩者很重要：私有計數已經增加，不表示另一個角色已經能讀到對應資料。

§16 的正向參數是 `(capacity, M, B) = (1,2,1)、(2,3,1)、(2,3,2)`。`capacity=1` 是用來縮小並放大邊界交錯的模型情境；正式 engine 的 ABI 仍依 §5 的容量限制，不能把模型參數直接當成未來 CLI 的合法範圍。

### 一步只能做一次共享存取

C／C++ 原始碼的一行，不一定能在模型裡當成一步。例如讀 state 再讀 tail，必須拆成兩步，讓 Producer 或 Controller 有機會插在中間。否則模型會直接排除本來要找的 EOS 反例。

同理，`tail.store`、`epoch.fetch_add` 與 `wake` 也是不同步驟。每一步可能改變共享狀態、角色的私有狀態及下一個 program counter。探索器從目前狀態列出所有可執行的下一步，再走到下一個狀態；碰到先前已見過的完整狀態，就不必重複探索它的相同後續。

去重時必須包含會影響未來的資訊。只記 `head`、`tail`，卻漏掉 waiters、sleeping 狀態、私有快照或 store buffer，就可能把兩個行為不同的情況混在一起，連帶漏掉反例。

## SC 與 TSO 在這裡各表示什麼

SC 是這份模型中較直接的規則：每次共享存取立即生效，所有角色的步驟形成同一個先後順序。它適合先找純粹的交錯錯誤，例如把 epoch 讀取移到重新檢查之後。

TSO 多加了每個角色自己的 FIFO store buffer。一般 store 先進入自己的 buffer，不會立刻改變共同記憶體；把最舊一筆 store 移到共同記憶體，是探索器可以獨立排程的動作。FIFO 表示同一個角色先排入的 store 先對外生效，沒有表示其他角色必須立刻看見它。

load 先從自己的 buffer 由新往舊找同一個位址；找得到就讀取自己的待發布值，找不到才讀共同記憶體。這個規則稱為 load forwarding。於是「我已經 store，自己也讀回新值」仍不能推出「對端已經看見」。

| 操作 | SC | 本模型的 TSO |
|---|---|---|
| 一般 store | 立即寫共同記憶體 | 放入該角色的 FIFO buffer |
| load | 讀共同記憶體 | 先讀自己的待發布 store，再讀共同記憶體 |
| 排出最舊 store | 不需要這個動作 | 可由探索器獨立選取 |
| seq_cst store、fetch_add | 原子地執行共享操作 | 先讓自己的 buffer 排空，才能原子執行該操作 |
| futex wait／wake | 依模型的比較、入睡與喚醒規則執行 | 先讓自己的 buffer 排空，再執行 futex 操作 |

「先排空」不能實作成順便把所有 store 一口氣寫出去，還不給其他角色插入的機會。一般 store 的排出本身就是模型允許的步驟。另一個容易漏掉的地方是角色已到結束位置，但 buffer 還有尚未對外生效的 store；此時仍要允許 buffer 繼續排出。

這些規則來自本專案 §16 的抽象模型。它沒有完整模擬 C／C++ 語言記憶體模型、編譯器最佳化或所有 CPU 行為；後續仍要確認語言實作使用的原子操作與這份協定相符。

## ALWAYS：先記版本，再重新檢查

以 not-empty 方向為例，Producer 先發布 tail，再增加 `ne_epoch`，最後 wake。Consumer 準備睡覺時，先記下 `ne_epoch`，再重新讀取可讀條件，最後才把記下的 epoch 交給 futex 比對。

```text
P: publish tail → bump ne_epoch → wake
C: read ne_epoch → recheck state/tail → futex_wait(ne_epoch, saved_epoch)
```

重新檢查與版本比對共同涵蓋了幾個時機：

| Producer 發布的時機 | Consumer 如何繼續 |
|---|---|
| 在 Consumer 重新檢查之前 | 重新檢查有機會直接看見資料，無須入睡 |
| 重新檢查之後、futex 比對之前 | epoch 已增加，比對不同值，不能依舊快照入睡 |
| Consumer 已睡著之後 | Producer 的 wake 喚醒睡在該 word 上的 Consumer |

在本模型的 TSO 規則下，Producer 必須先排空自己的普通 store，才能增加 epoch。這讓「讀到新的 epoch」與「發布資料的 store 已對外生效」之間有可檢查的順序，而不是只憑程式碼看起來寫在前面。

`always_epoch_after_recheck` 刻意把等待端改成先重新檢查，再讀 epoch。此時可以出現：Consumer 先讀到空 ring，Producer 接著發布、增加 epoch 並 wake，Consumer 最後才讀到新 epoch，再用這個新值入睡。資料已存在，但它帶進 futex 的版本正好也是新值，版本比對不會救回先前過期的空佇列判斷。

這個錯誤只要 SC 就能形成，不必先訴諸 CPU 弱序。閱讀反例時應先核對這三個事件的先後順序，再看更細的 memory ordering。

## COND：只在有人等時通知，為什麼更難

ALWAYS 每次發布都增加 epoch 並 wake。COND 想省掉不必要的通知，所以發布端先看 waiters；只有看到有人等，才走通知路徑。等待端因此多了「登記自己正在等」這一步。

問題出在兩邊同時看不到對方：Producer 沒看到 waiter，決定不通知；Consumer 沒看到已發布資料，決定入睡。§7.4 指定四個存取使用 seq_cst：

```text
P: publish tail  →  load ne_waiters
C: store ne_waiters=1  →  recheck tail
```

在 seq_cst 全序裡，如果 Producer 的 waiters load 先發生，它之前的 tail 發布也必須更早；Consumer 在登記後重新檢查 tail，就能看到已發布的資料。如果 Producer 的 waiters load 較晚，它就會看到登記，負責增加 epoch 並通知。兩邊不能同時用「對方還沒做」作為決策依據。

`cond_plain_store` 把關鍵 store 改回一般 store。TSO 下，Producer 的 tail 可以還留在自己的 buffer；Consumer 的 waiter 登記也可以還留在另一個 buffer。接著兩邊的 load 都讀到舊的共同記憶體值。之後即使各自的 buffer 終於排空，也不能補發一個先前已決定略過的通知。

`cond_no_recheck` 則保留登記，卻拿掉登記後重新檢查。Producer 可以在登記之前完成發布，看到 waiters 仍為零而略過 wake。Consumer 再登記與入睡，就失去用重新檢查發現已存在資料的機會。這個變體用 SC 就足以檢查。

not-full 方向依同樣關係交換 head 與 tail、Producer 與 Consumer。Controller 改 lifecycle state 時則無條件通知，不依 waiters 決定是否喚醒，避免把結束流程綁在資料端的條件通知上。

## EOS：為什麼先讀 state 才能讀 tail

DRAINING 表示 Producer 已完成最後一次發布，Controller 正在讓 Consumer 把剩餘資料收完。Consumer 並不是看到 DRAINING 就立刻結束；它還要確認從這次讀到的 tail 看來，已經沒有可收的訊息。

`eos_tail_then_state` 刻意用相反順序。下面是依協定排出的交錯示意，還沒有代表某次執行的完整 trace：

| 次序 | 角色 | 動作 |
|---|---|---|
| 1 | C | 讀到舊 tail，判斷沒有新訊息 |
| 2 | P | 發布最後的訊息，完成 flush，再設 `p_done` |
| 3 | K | 看見 `p_done`，把 state 改成 DRAINING |
| 4 | C | 讀到新的 DRAINING，搭配先前的舊 tail 判斷 EOS |

最後的 state 與先前的 tail 各自都可能是合法讀值，問題是兩者來自不相容的時間。模型要在 C 結束的當下檢查完整序列，才能指出「沒有 deadlock，卻提早結束」這一類錯誤。

正確順序先讀 state，再讀 tail。若 state 還是 RUNNING，這次即使讀到空 ring，也只會得到 WOULD_BLOCK，之後還有機會再檢查；若已讀到 DRAINING，接下來讀 tail 才能對照 Producer 完成發布後的狀態。這段推理仍以模型中 Producer、Controller 的發布順序為前提，後續實作不能遺漏那條順序。

## Batch：手上有資料，卻還沒有發布

`stage` 把訊息準備好，`flush` 才推進共享 tail。若 Producer 每 B 筆才 flush，私有的 `staged` 與共享 tail 之間就可能暫時不同。

用 `capacity=1、M=2、B=2` 想一遍 `no_autoflush`：Producer 準備第一筆後，已占用唯一的 slot，但共享 tail 還是零。它想準備第二筆，發現 ring 已滿，於是等 Consumer 釋放。Consumer 只看得到未推進的共享 tail，認為沒有訊息，等 Producer 發布。Controller 的 `p_done` 還沒設，也不能進入 DRAINING。

這時各自的判斷都符合眼前讀值，卻形成互相等待。修正點是進入等待前先 flush 手上尚未發布的 staged 訊息，讓 Consumer 有機會前進。這就是 D2／I11 要求的自動 flush；它同時是 API 的語意，不能只靠呼叫端「記得偶爾 flush」。

Consumer 持有 deferred slot 的方向在正式協定中也有相對應的 `flush_release()`。不過 §16 的 Consumer 工作負載是 peek 後立即 release，這個小型負向案例主要驗證 Producer staged 的等待邊界，不能據此聲稱已窮舉所有 Consumer batch 使用方式。

## 看懂 checker 的成功與失敗

在專案根目錄的 WSL 執行 Gate：

```bash
python3 model/check.py --all
```

若要先追一條短反例，可以只跑等待前沒有自動 flush 的變體：

```bash
python3 model/check.py --variant no_autoflush --memory-model SC --capacity 1 --messages 2 --batch 2
```

想把同一個 case 存成可供工具閱讀的報告，可加 `--output`；`--json` 則改以 JSON 輸出到標準輸出：

```bash
python3 model/check.py --variant eos_tail_then_state --memory-model SC --capacity 1 --messages 2 --batch 1 --json
```

JSON 的 `counterexample` 保存動作序列，`failure_state` 保存違反性質時的共同記憶體、三個角色的 program counter 與 store buffers。文字輸出的 `states` 是找到的相異模型狀態數，不能當成不同執行序列的總數；多條路徑可能到達同一個狀態，探索器會將它們去重。

一個 case 的結果與整個 Gate 的退出碼是兩件事。`always`、`cond_seqcst` 的指定正向 case 應該找不到反例；刻意破壞協定的 case 則必須找得到實際反例。只讓正向 case 通過，還不能確認 checker 是否真的有能力抓到目標錯誤。

| case 的預期 | 實際觀察 | 對 Gate 的意義 |
|---|---|---|
| PASS | 所有可達狀態探索完，未找到違反性質 | 符合預期 |
| FAIL | 找到可重播的違反性質路徑 | 符合預期 |
| PASS | 找到反例 | 必須停下調查，不能進入 Phase 2 |
| FAIL | 沒找到反例 | 需檢查模型、變體與預期，不可直接把它當成功 |
| 任一預期 | 因資源限制沒有完成探索 | 不能宣稱 PASS |

「預期 FAIL」只用來比對實際結果，不可拿來決定探索器應該回傳什麼。每個負向 case 都應該能從初始狀態，依列出的真實轉移一步步走到違反性質的狀態。

單一 case 若使用規格以外的參數，可能沒有內建預期值；要驗證自己的假說，可明確指定 `--expect PASS` 或 `--expect FAIL`。`--max-states` 限制最多保存的相異狀態；達到上限時會回報 INCOMPLETE，Gate 不應把它當成正確性證據。

## 從程式入口追到一次轉移

原始碼放在 [model/check.py](../../model/check.py)。先沿著一條命令追，不必一開始記下所有 program counter 的編號：

1. `main()` 解析參數，建立單一 `Config` 或由 `all_cases()` 列出 Gate 的參數組。
2. `explore()` 用 `initial_state()` 建立起點，準備 DFS stack 與已看過的狀態集合。
3. `successors()` 依每個角色的 program counter 產生下一步；TSO 下另外列出每個非空 FIFO 的最舊 store 排出動作。
4. `load()` 決定讀自己的 buffer 或共同記憶體；`memory_store()` 區分一般 store 與需要先排空 buffer 的 store；`atomic_increment()` 與 `wake()` 也檢查這項前提。
5. 探索器檢查轉移攜帶的 slot 違規、`state_violation()` 的狀態條件，以及沒有後繼時是否滿足 `terminal()`。找到反例就保留目前路徑；沒有反例才繼續探索所有尚未見過的狀態。
6. 探索完成後才由 `expected_result()` 或命令列提供的預期值比對結果，形成 `matched` 與整體退出碼。

`Actor.count` 在 Producer 代表已準備的訊息數，在 Consumer 代表已讀取的訊息數；Producer 的 `published` 則記錄已交給發布路徑的範圍。`snapshot` 保存某一步讀到的 state 或 tail，讓下一步可以沿用舊觀察。若每一步都直接重讀最新共享值，就無法重現「先讀 tail，再讀到新的 DRAINING」這個錯誤。

完整交付的檢查也分成兩層。Consumer 讀 slot 時，模型要求讀值等於下一個預期 position；只有通過才推進已讀筆數。等 Consumer 到達 END，再要求筆數等於 M。這樣才能以逐筆順序檢查搭配結束計數，確認收到的是 `0..M-1`。

`terminal()` 要求三個角色都到達 END，而且 store buffers 全空。K 在 `p_done` 還是零時採 guarded await，沒有產生持續讀零的忙輪詢 self-loop；否則 P、C 都睡死時，K 的無效輪詢仍會讓狀態看起來「還有下一步」，掩蓋這份模型想找的 deadlock。

## 對照實際找到的反例

以下摘錄是本階段執行單一 case 時得到的動作，不是完整軌跡，也不保證是最短反例。重跑上面的命令可以看到從初始狀態開始的完整 trace；若改變轉移列舉順序，第一條找到的反例可能不同。

### 讀完資料後，也可能錯過結束通知

執行：

```bash
python3 model/check.py --variant always_epoch_after_recheck --memory-model SC --capacity 1 --messages 2 --batch 1
```

這次找到的路徑已經交付兩筆資料，Consumer 準備等下一次狀態變化。最後的關鍵動作是：

```text
C.wait.load state=0
C.wait.load tail=2; ready=0
K.load p_done=1
K.store state=DRAINING
K.fetch_add ne_epoch
C.load ne_epoch=3
K.futex_wake ne_epoch; end
C.futex_wait ne_epoch expected=3 actual=3; sleep
```

`state=0` 在這份模型代表 RUNNING。Consumer 的重新檢查先發生，Controller 隨後才進入 DRAINING、增加 epoch。Consumer 接著記下的是新 epoch；Controller wake 時它尚未睡下，最後的 futex 比對又恰好相等。Producer 與 Controller 都已結束，Consumer 卻睡著了。

這條反例提醒我們，epoch 保護的 predicate 包含生命周期變化；不能只用「有沒有漏收資料」判斷等待是否正確。

### TSO 的第一條反例出現在 not-full 方向

執行：

```bash
python3 model/check.py --variant cond_plain_store --memory-model TSO --capacity 1 --messages 2 --batch 1
```

在這次找到的路徑裡，Producer 已記下 ring 滿的觀察，也已發出 `nf_waiters=1` 的 store，但它還在自己的 buffer。Consumer 讀完第一筆後，形成下面的順序：

```text
C.store head=1; release
C.store_buffer_flush head=1
C.load nf_waiters=0; skip notify
P.store_buffer_flush nf_waiters=1
P.futex_wait nf_epoch expected=0 actual=0; sleep
```

Consumer 已釋放空間，但看不到尚未對外生效的 Producer waiter，所以略過通知。Producer 進入 futex 前雖然排出了自己的 waiter store，這個排出已經太晚；它不能讓 Consumer 回頭補發通知。之後 Consumer 把目前已發布的資料收完，也會在 not-empty 上入睡，留下 deadlock。

這與前面用 not-empty 解釋的原理相同，只是這條實際路徑先在 Producer 等空間的方向觸發。把兩個方向對稱實作，仍要分別核對共享欄位與角色。

### EOS 不完整交付與沒有自動 flush 是不同失敗

`eos_tail_then_state` 的實際軌跡末段是：

```text
C.load tail=1
P.store tail=2
P.fetch_add ne_epoch
P.futex_wake ne_epoch
P.store p_done=1; end
K.load p_done=1
K.store state=DRAINING
C.load state=1; available=0
```

Consumer 先保存 tail=1；後來雖然共享 tail 已推進到 2，它判斷 available 時仍使用自己的舊快照。checker 因而指出 `incomplete delivery: received 1 of 2`。這條路徑不需要等所有角色走到共同終態；Consumer 一旦提早結束，就已違反完整交付。

`no_autoflush` 的反例則能看到第一筆 `slot[0]=0` 已 stage，共享 tail 卻仍為零。最後 Producer 睡在 `nf_epoch`，Consumer 睡在 `ne_epoch`，K 等不到 `p_done`。兩者分別檢查錯誤的結束判斷與互等，不能只用「程式沒有正常完成」籠統描述原因。

## 這份模型檢查哪些性質

第一類是資料安全性：Consumer 只能讀已發布的 slot；Producer 只能覆寫已釋放的 slot。第二類是完整交付：C 一旦結束，收到的序列必須剛好是 `0..M-1`，不能只比總筆數。第三類是 deadlock：若還有角色未完成，但沒有任何可執行的角色步驟或 buffer 排出動作，就找到無法繼續的狀態。

這裡的 deadlock 判定沒有替作業系統建立公平性保證。如果一直存在某個可執行動作，排程卻永遠不選它，單靠「沒有無後繼的非終態」不能證明一定前進。同樣地，若程式反覆繞圈但仍有下一步，那是 livelock 或無限路徑問題，不能因為狀態去重後探索結束，就說已經證明它不會發生。

模型的 PASS 只對實際走訪的容量、訊息數、batch 與記憶體模型成立。它不涵蓋真正 Linux futex 的實作、fd 繼承、程序 crash、記憶體配置失敗、訊息 payload 的所有內容、任意容量，也不表示後續 C／C++／Rust 程式沒有寫錯。這些需要其他階段的測試、注入與語言工具來補足。

## 練習與答案

### 1. wake 發生過一次，Consumer 之後再睡下去，會自動收到先前那次通知嗎？

<details>
<summary>答案與檢查依據</summary>

不會。模型中的 wake 只喚醒當時睡在該 word 上的角色。Consumer 要靠 epoch 與重新檢查，判斷先前觀察是否已過期；對照 §7.2、§16.2。

</details>

### 2. 在 TSO 模型中，Producer store 後自己 load 回新值，能推出 Consumer 也會讀到新值嗎？

<details>
<summary>答案與檢查依據</summary>

不能。Producer 的 load 可能由自己的 store buffer forwarding，Consumer 仍可能讀到尚未更新的共同記憶體。核對模型的普通 store、FIFO 排出與 load 路徑。

</details>

### 3. 把 epoch 讀取移到 recheck 後，為什麼 futex 的原子比較與入睡仍然不夠？

<details>
<summary>答案與檢查依據</summary>

Consumer 可以先確認空 ring，再讓 Producer 完成發布、bump 與 wake，最後讀取已更新的 epoch。futex 收到的 expected 正好等於新值，就無法辨識那個空 ring 判斷其實已過期。`always_epoch_after_recheck` 就是這個順序的負向案例。

</details>

### 4. C 正常結束、三個角色也沒有卡住，這一個 case 就通過了嗎？

<details>
<summary>答案與檢查依據</summary>

還要檢查完整交付及 slot 性質。`eos_tail_then_state` 可能讓 C 太早判定 EOS；沒有 deadlock 不代表訊息已全部收到。對照 §16.3。

</details>

### 5. `capacity=1、B=2` 時，Producer 要等第二個 slot 才能湊滿 batch，怎樣避免互等？

<details>
<summary>答案與檢查依據</summary>

在等待 writable 之前先 flush 已 staged 的訊息。Consumer 因此能看到第一筆、讀完並釋放 slot。批次門檻不能阻止協定為了前進而提早發布；對照 D2、I11 與 §7.2。

</details>

## 面試時如何交代證據

可以從一條具體的失敗路徑說起：Consumer 在哪一步讀到空 ring、Producer 何時發布與 wake、Consumer 又帶著哪個 epoch 入睡。接著說明你把共享存取拆成轉移，怎樣用 store buffer 區分 SC 與 TSO，並用刻意破壞的變體驗證 checker 確實會找出反例。

若被問「這樣是否證明 lock-free queue 正確」，應回到檢查範圍：這一階段驗證有限參數下的發布、等待與 EOS 協定，沒有驗證尚未存在的語言實作，也沒有證明排程公平或任意工作負載下的 liveness。能把反例、修正理由和未覆蓋範圍放在同一段說明裡，比只說「模型全部跑過」更容易讓人判斷工程能力。
