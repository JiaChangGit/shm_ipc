# 證據

這一頁給要查證的人。各章的說法規定在哪裡、怎麼檢查、結果放在哪裡，還有哪些沒有檢查到，都列在這裡。想弄懂原理，看[各章](README.md)就好。

這裡的次數和結果是各階段完成時留下來的，不代表現在的程式剛重跑過。目前的狀態看 [PROGRESS](../../PROGRESS.md)。2026-12-26 以前的長版教材還在 [Git 裡](https://github.com/JiaChangGit/shm_ipc/tree/82fe5f7/docs/learning)。

規格寫 § 的地方都是 [PLAN](../PLAN.md) 的節號，D 開頭的是[偏離紀錄](../deviations.md)。

## 第 0 章

規格在 §3（環境）、§7.6（spin）、§9.1（訊息內容）。結果在 [phase-0.json](../../reports/phase-0.json) 和 [environment.json](../../reports/environment.json)。

| 項目 | 規則 |
|---|---|
| 訊息內容 | 位元組 0 到 7 是序號，8 到 15 是時間，之後由 `mix(base + k)` 產生，都是 little-endian |
| 長度 | `16 + mix(base ^ 0x5851F42D4C957F2D) % (max_payload - 15)` |
| 延遲分格 | 496 格，8 以下各一格，之後每個數量級分 8 段，格寬最多是數值的 12.5% |
| spin 上限 | 從 256 開始，範圍 16 到 16384，每 32 次用一次最大值 |

- 教材裡改錯公式的示範，2026-12-26 在副本裡跑過。C 自己送一萬筆是 `OK`，接上 C++ 是 `PROTOCOL_ERROR`，`len_errors` 是 1。
- 摘要相同不能證明內容永遠不會壞，所以正確性測試還是逐 byte 比對。
- `probe` 的每一項能力分開列出。`futex_waitv` 不是必要的，缺了不算失敗。

## 第 1 章

規格在 §7 和 §16，程式是 [model/check.py](../../model/check.py)，規則寫在 [model/README.md](../../model/README.md)。結果在 [phase-1-model.json](../../reports/phase-1-model.json)。

故意寫錯的版本有五個，每一個都要找到出錯的走法：

- `cond_plain_store`，四個讀寫沒有都用 `seq_cst`，兩邊都睡著。
- `cond_no_recheck`，登記以後沒有再看一次，兩邊都睡著。
- `always_epoch_after_recheck`，先看才抄 `epoch`，兩邊都睡著。
- `eos_tail_then_state`，先讀 `tail` 才讀 `state`，少收一筆。
- `no_autoflush`，睡以前沒有先交出去，兩邊都睡著。

模型的範圍：

- 參數是 `(容量, 筆數, 批次)` 三組，(1,2,1)、(2,3,1)、(2,3,2)。容量 1 只用在模型裡。
- 每一步只准一次共用讀寫。一般的寫先排進自己的隊伍，`seq_cst` 的寫、`fetch_add` 和 futex 都要等隊伍清空。讀的時候先看自己的隊伍。
- 模型沒有算逾時，免得時間到了自己醒來，把錯誤蓋住。
- 沒有保證排程公平，也沒有找「一直在動卻沒有進展」的情況。編譯器最佳化、真的 futex、當掉和任意容量都不在裡面。
- `ipc-store-buffer` 的次數每次、每台電腦都不同。`seq_cst` 那一行不是 0 會回傳 1，單元測試裡有這一項。

## 第 2 章

規格在 §5（配置）、§6（發布和接上）。結果在 [phase-2.json](../../reports/phase-2.json)。

| 位置 | 內容 |
|---|---|
| 0x000 | magic、版本、容量、每格大小，建立後不再改 |
| 0x080 | `state`、作廢的原因、量測階段，只有 Controller 寫 |
| 0x100、0x180 | `head`、`tail` |
| 0x200 到 0x2C0 | 兩組 `epoch` 和 `waiters` |
| 0x1000 起 | 每一格先是 16 bytes 的序號、長度和保留欄位，再來是內容，對齊 64 bytes |

容量 4、內容最多 64 bytes 時，一格 128 bytes，整塊 4,608 bytes。

佇列是空的時候，`state` 決定兩邊各得到什麼。前面是 Producer 拿格子，後面是 Consumer 看下一筆：

| `state` | 得到什麼 |
|---|---|
| INIT、READY | `INVALID_STATE`，`INVALID_STATE` |
| RUNNING | `OK`，`WOULD_BLOCK` |
| STOPPING | `SHUTTING_DOWN`，`WOULD_BLOCK` |
| DRAINING | `SHUTTING_DOWN`，`END_OF_STREAM` |
| STOPPED | `SHUTTING_DOWN`，`INVALID_STATE` |
| ABORTED | `SESSION_ABORTED`，`SESSION_ABORTED` |

其他細節：

- 一個 endpoint 同時只能拿一格。拿著還沒寫完就 `flush`，會得到 `INVALID_STATE`。`flush` 本身不看 `state`，所以停止時已經寫好的還是送得出去。
- 接收的空間太小會得到 `INVALID_ARGUMENT`，那一筆還在，換大一點的再收一次就好。
- 接上時先檢查檔案大小和封印，再只對應前 4,096 bytes，全部檢查過才對應整塊。容量和每格大小抄一份自己留著，之後不再讀共用的。
- 封印擋的是把檔案縮小，害對方讀到一半收到 SIGBUS。它沒有讓內容變成可以相信。
- 指向格子的指標就在共用記憶體裡。不信任對方時，先複製再解析。
- 共用的位置是 64-bit 一直往上加，U5 從 `2^32 - 5` 開始送收 10,000 筆。沒有處理加到 `2^64` 繞回來的情況。
- 亂改內容的測試（U10、`selftest corrupt`）是在讀之前或讀之後改，所以漏掉過[讀的過程中被改](double-fetch.md)的那個錯。

## 第 3 章

規格在 §7 和 §8.7。結果在 [phase-3.json](../../reports/phase-3.json)，另有一份[獨立審查](../../reports/phase-3/review.json)。

| 模式 | 放好資料的那一邊 | 等的那一邊 |
|---|---|---|
| POLL | 不叫 | 一直看，每 1,024 次看一次時間 |
| ALWAYS | `epoch` 加 1，一定叫 | 抄、再看、睡 |
| COND | 有人登記才加 1、才叫 | 先登記，再抄、再看、睡 |

等待有這些測試：

| 測試 | 檢查什麼 |
|---|---|
| U11 | 空的佇列等 200 毫秒，要準時回來 |
| U12 | 等以前有沒有先交出去、先還回去 |
| U14 | 同一個程式的兩條執行緒，三種模式，給 TSan 檢查 |
| U15 | 兩個程式各傳 20 萬筆，每次最多睡 5 秒，`late_ready` 和 `slice_timeouts` 都要是 0 |
| `wait_edges` | 控制訊息不能被等待函式拿走，被打斷不能延長期限，白叫一次要繼續等 |
| `state_wait` | 改 `state` 時兩個 `epoch` 都要加，等的人要醒來 |

- 控制 socket 上有東西可讀，不等於對方不在了。只有斷線或錯誤才算。
- 叫醒失敗時，資料可能已經交出去了，所以回報 `SYSTEM_ERROR`，不能當成沒送過再送一次。
- TSan 只跑同一個程式裡的 U14，不能拿來說三個程式的版本也檢查過。
- 50 毫秒是程式自己檢查的間隔，電腦很忙時可能更久。

## 第 4 章

規格在 §8 和 §10。結果在 [phase-4.json](../../reports/phase-4.json)。

控制訊息固定 16 bytes，依序是 32-bit 的種類、32-bit 的代碼、64-bit 的參數。

| 作廢原因 | 意思 |
|---|---|
| 1 | worker 提早不見，或結束碼不是 0 |
| 2 | worker 自己回報錯誤，或控制訊息不合規定 |
| 3 | 啟動時沒有在期限內接上 |
| 4 | 整輪超過時間 |
| 5 | Controller 收到 SIGINT 或 SIGTERM |
| 6 | 說做完了，卻沒有在 5 秒內離開 |
| 7 | Controller 自己的操作失敗 |

- worker 固定從 fd 3 拿控制 socket，從 fd 4 拿共用記憶體。Controller 先把它們複製到 10 號以後再搬過去，免得互相蓋掉。
- 收到 START 時，`state` 可能已經往前走了，Consumer 要接受 `DRAINING`（D004）。
- `STOPPED` 以後還要等結束碼，可能再變成 `ABORTED`（D002）。
- 在第 N 筆當掉，是指第一次到達或超過 N 的那次交出（D003）。沒有經過那個地方就不會當，例如 POLL 從來不叫人，就不會經過「叫完以後」。
- 正常結束時，送出、收到、`head`、`tail` 四個數字要相等。作廢的那一輪不適用。
- 三種 worker 的故障測試放在 [test_c_runtime.py](../../tests/test_c_runtime.py)，包含先說做完再用結束碼 7 離開的那一個。
- 網頁那兩段由 [record_steps.py](../../scripts/record_steps.py) 錄。它用 strace 記控制訊息和結束碼，另外從外面讀共用記憶體，連續兩次順序一樣才存。

## 第 5 章

規格在 §13 和 §14。C 版的結果在 [phase-5.json](../../reports/phase-5.json)。

- 案例寫在 [scenarios.json](../../tests/scenarios.json)，判定在 [ipc_test_support.py](../../scripts/ipc_test_support.py) 的 `validate_clean`。
- 每個案例有自己的 process group。逾時就記 FAIL，再全部結束。
- T010 每隔一下就打斷 Consumer，第一次逾時要落在 1,000 到 1,300 毫秒。
- 掃描每一個位置時，先跑一次看總共 K 次，再從 1 掃到 K+5。K 超過 600 時，前 300 個全掃，後面等距取 300 個。算的是專案自己那一層函式，不包含標準函式庫裡面的。
- 連續跑 300 秒，每 10 秒記一次檔案數和記憶體（PSS）。後半段一直往上就算失敗。五分鐘沒事，不等於更久也沒事。
- fuzz 跑 120 秒，從 72 個合法的樣子開始改，見 [c/fuzz/README.md](../../c/fuzz/README.md)。它只在一個程式裡做，沒有檢查等待。
- 第一次跑整批時，外面的工具在 3,600 秒把它停掉，當時已經過了 197 個。剩下 2 個補跑，兩批都留著（D005）。

## 第 6 章

規格在 §6、§7 和 §11。結果在 [phase-6.json](../../reports/phase-6.json)。

| 檢查 | 結果 |
|---|---|
| [Release](../../reports/phase-6/gate-main/result.json) | 199 個案例通過 |
| [ASan](../../reports/phase-6/gate-asan/result.json) | 83 個通過，被殺掉的程式不會做最後的漏記憶體檢查 |
| [大容量和五分鐘](../../reports/phase-6/gate-large-soak/result.json) | 2 個通過 |
| [每個位置當一次](../../reports/phase-6/gate-sweep/result.json) | 859 個位置通過 |

- 編譯清單裡沒有 C 版的程式，也沒有連結 C 版的函式庫。
- `std::atomic_ref` 只用在兩邊同時會讀寫的欄位（D006）。跨程式共用記憶體不在 C++ 標準的規定裡，這裡靠的是 x86-64 Linux 上的實際行為。
- 移動 Producer 時，手上的格子還有效。指定給一個本來就有內容的 Producer，舊的格子會失效。
- 第一次五分鐘測試失敗，是測試工具在程式做完以後還去量它，不是佇列的錯（D007）。原始紀錄在 [pre-soak-fix](../../reports/phase-6/pre-soak-fix/raw-manifest.json)。

### 有一次 late_ready 不是 0

[seed 5 的那一輪](../../reports/phase-6/host-oom/seed05-case.json)傳完 200,000 筆，內容都對，但是 `late_ready` 在 Producer 是 3，在 Consumer 是 5，照規定記為失敗。

同一段時間電腦的記憶體用完，Linux 殺掉了一個 python 程式，[系統紀錄](../../reports/phase-6/host-oom/dmesg/result.json)留著。沒有證據說明那個程式和測試有關，也沒有辦法把這 8 次對上記憶體用完的時間。所以原因到現在還是不知道。

環境恢復以後，用一樣的參數[單獨重跑一次](../../reports/phase-6/host-oom/recheck-seed05/result.json)是 0。那只說明那一次沒有發生，不能取消原本的失敗。整件事寫在[有一次失敗，到現在不知道原因](mistakes/unknown-cause.md)。

## 第 7 章

規格在 §13.8。結果在 [phase-7.json](../../reports/phase-7.json)，判定規則的由來在 [D010](../deviations.md#d010互通另查兩端的-engine-與喚醒方式)。

兩邊只靠五份約定合作。C 的程式在 `c/src`，C++ 的在 `cpp/src`：

| 約定 | 寫在哪裡 |
|---|---|
| 怎麼啟動 | `controller.c`，`controller.cpp` |
| 控制訊息 | `ctrl.c`，`control.cpp` |
| 記憶體配置 | `layout.c`，`layout.hpp` |
| 等待和叫醒 | `wait.c`，`wait.cpp` |
| 統計檔 | `worker.c`，`worker.cpp` |

判定的範圍：

- 32 個是四種搭配，乘上 T003、T004、T017、T021，再乘上兩種叫醒的方式。
- 自己醒來超過一次，而且超過全部的一半，才判失敗。只等過一次的案例看不出來。
- 也要確認真的有開到另一種語言的程式。看統計檔裡的 `engine`，還有 Controller 記下的路徑。T021 的 Consumer 被殺掉，沒有統計檔，只能看路徑。
- 100 組隨機延遲、每個位置當一次、五分鐘測試，都只有同語言的結果。沒有試過新版配舊版。

## 第 8 章

規格在 §14。正式數字在[報告](../../bench/report/report.md)，狀態在 [phase-8.json](../../reports/phase-8.json)。

從保存的原始紀錄重算一次，要和正式報告一字不差：

```bash
mkdir -p /tmp/showcase && tar -xzf reports/phase-8/evidence/raw.tar.gz -C /tmp/showcase
python3 -B scripts/analyze_results.py --input /tmp/showcase/showcase --output /tmp/showcase-report
cmp /tmp/showcase-report/report.md bench/report/report.md && echo identical
```

這些情況會判定不能用，整組就不給數字：

- 沒有正常結束，筆數不符，或有程式沒回收。
- 執行檔、參數或語言和計畫不同。
- 量的時間不是 5 秒（容許少 0.1 秒、多 0.3 秒）。
- 延遲的紀錄沒有涵蓋每一筆。
- 其實是另一次執行的結果。審查時發現[同一份可以算兩次](mistakes/copied-sample.md)，才補上這一條。

- 延遲只記在格子裡，報告寫的是那一格的上界。C 的 P99 是 49.15 微秒，C++ 是 45.06，剛好是相鄰的兩格，不能說哪個比較快。
- 4,096 bytes 那一組的每秒 6,790 MiB，沒有包含產生和逐 byte 檢查內容的時間。
- 沒有正式量過 COND、lease 和批次，也沒有和 pipe、socket 比過。每組三次，不能做統計檢定。
