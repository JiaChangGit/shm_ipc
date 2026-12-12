# Phase 7：讓 C 和 C++ 的程序共用同一塊記憶體

Phase 6 結束時，C 與 C++ 各有一套完整的 Controller 和 worker，也各自通過數百個案例。這一階段讓 C 的 Producer 把訊息交給 C++ 的 Consumer，再反過來做一次。

兩套程式都不用改。要回答的是另一個問題：**各自通過的測試，為什麼還不能證明兩邊對同一份規格的理解相同？** 本篇先追一次跨語言的執行，再示範兩個只有互通才看得到的錯誤，其中一個連原本的互通判定也看不到。

完成狀態以 [PROGRESS.md](../../PROGRESS.md) 與 [Phase 7 報告](../../reports/phase-7.json) 為準。

## 先跑一次

在專案根目錄的 WSL/Linux 執行：

```bash
python3 -B scripts/build_all.py --engine c --preset release
python3 -B scripts/build_all.py --engine cpp --preset release
python3 -B scripts/test_all.py --suite interop
```

約 35 秒，最後一行應是 `RESULT status=PASS passed=32`。32 是這樣來的：

| 有序配對（Producer → Consumer） | 案例 | 通知模式 |
|---|---|---|
| C→C、C→C++、C++→C、C++→C++ | T003 變動長度、T004 慢 Consumer、T017 batch 8、T021 Consumer 在釋放 head 之前被殺 | always、cond |

4 × 4 × 2 ＝ 32。配對是有序的：C→C++ 測的是「C 發布、C++ 釋放」，C++→C 走的是另一半程式碼。

[scenarios.json](../../tests/scenarios.json) 沒有寫 32 筆重複的資料，只列出四種配對和八個既有案例的 ID，由 [test_all.py](../../scripts/test_all.py) 的 `interop_cases` 展開。參數、期限與判定直接取自原案例，所以日後改了 T004，互通版會跟著改，不會有兩份慢慢走樣。

## 追一次 C→C++ 的執行

也可以不經過 harness，自己啟動：

```bash
C=$PWD/build/c/release/ipc-c
X=$PWD/build/cpp/release/ipc-cpp
$C run --messages 100000 --varlen --producer-exe $C --consumer-exe $X --out-dir /tmp/ipc-c-to-cpp
grep -o '"engine":"[a-z]*"' /tmp/ipc-c-to-cpp/producer.s0.json /tmp/ipc-c-to-cpp/consumer.s0.json
```

第二個命令應該分別印出 `c` 與 `cpp`。`--out-dir` 要是新的目錄。

```mermaid
sequenceDiagram
    participant C as ipc-c run<br/>Controller（C）
    participant M as memfd<br/>header 與 ring
    participant P as ipc-c worker<br/>Producer
    participant X as ipc-cpp worker<br/>Consumer
    C->>M: 建立、填 header、加 seals、state=READY
    C->>P: fork、exec ipc-c（fd 3 控制 socket、fd 4 memfd）
    C->>X: fork、exec ipc-cpp（同樣的 fd 3、fd 4）
    P->>M: 驗證 header，映射
    X->>M: 驗證 header，映射
    C->>P: START
    C->>X: START
    P->>M: 寫 slot，release store tail，epoch+1，futex wake
    X->>M: acquire load tail，讀 slot，release store head
```

兩個 worker 沒有連結同一個函式庫，也不呼叫對方的函式。它們能合作，靠的是五份寫死在 [PLAN](../PLAN.md) 裡的約定：

| 約定 | 內容 | C 的位置 | C++ 的位置 |
|---|---|---|---|
| 啟動 | argv 的順序、fd 3 與 fd 4 的意義（§8.8） | `spawn_worker`，`c/src/controller.c` | `Child::spawn`，`cpp/src/controller.cpp` |
| 控制訊息 | START、DONE 等 frame 的位元組配置 | `c/src/ctrl.c` | `cpp/src/control.cpp` |
| 記憶體配置 | 每個欄位的 offset 與寬度（§5） | `c/src/layout.c` | `cpp/src/layout.hpp` |
| 同步 | 哪個欄位用 release／acquire，哪個 word 拿來 futex wait（§6、§7） | `c/src/queue.c`、`c/src/wait.c` | `cpp/src/queue.cpp`、`cpp/src/wait.cpp` |
| 輸出 | 統計檔的欄位（§9.7） | `c/src/worker.c` | `cpp/src/worker.cpp` |

Controller 由 Producer 的 engine 擔任，所以四種配對也順帶讓兩個 Controller 各自啟動過對方的 worker。

## 第一個錯誤：同語言測試全部通過，換了對手才失敗

假設寫 C++ 的人把 slot 的兩個欄位看反了：`length` 應該在 +8、保留欄位在 +12，他寫成相反。結構定義和旁邊的 `static_assert` 出自同一個人的理解，所以一起寫錯，編譯照樣通過。

2026-12-12 在副本裡植入這個錯誤，結果是：

| 測試 | 結果 |
|---|---|
| C++ 的原生單元測試 | 22 個全過 |
| C++ 的 smoke 與 scenario | 37 個全過 |
| 互通，同語言配對 | 16 個全過 |
| 互通，跨語言配對 | **16 個全部失敗** |

C++ 自己寫、自己讀時，兩邊錯得一樣，資料完全正確。C 的 Producer 在 +8 寫長度，C++ 的 Consumer 到 +12 去讀，讀到 0，長度檢查不通過，一筆都沒收就以 `PROTOCOL_ERROR` 結束。

**`static_assert` 證明的是「程式符合寫程式的人的理解」，不是「理解符合規格」。** 要驗證後者，需要另一個獨立讀過規格的實作。這就是這個專案堅持兩套核心互不連結（PLAN 的 R2）的理由：共用一份 header 檔雖然省事，這種錯誤也就永遠看不到。

## 第二個錯誤：跑完了，資料也對，但喚醒全部送錯地方

再假設看反的是兩個 futex word：`not_empty_epoch`（0x200）與 `not_full_epoch`（0x280）。照著做一次，約一分鐘：

```bash
D=$(mktemp -d /tmp/ipc-swap.XXXXXX)
git archive HEAD | tar -x -C "$D"
cd "$D"
sed -i 's/not_empty_epoch/SWAP/g; s/not_full_epoch/not_empty_epoch/g; s/SWAP/not_full_epoch/g' cpp/src/layout.hpp
python3 -B scripts/build_all.py --engine c --preset release
python3 -B scripts/build_all.py --engine cpp --preset release
ctest --test-dir build/cpp/release                                   # 22 個全過
python3 -B scripts/test_all.py --engine cpp --suite smoke            # 12 個全過
python3 -B scripts/test_all.py --suite interop --case 'T040-c-cpp-T004'
```

最後一個命令會失敗，訊息像這樣（次數每次略有不同）：

```text
FAIL engine=c case=T040-c-cpp-T004 duration=18.225
ERROR: producer: 363 of 363 waits ended by the slice, not by the peer; consumer: 290 of 291 waits ended by the slice, not by the peer
```

注意 `ERROR` 只有這一種抱怨。exit code 是 0，兩邊都是 20,000 筆，gaps、dups、corrupt、len_errors 都是 0，程序也都回收了。**原本的每一條判定都通過**，只是時間從 4 秒變成 18 秒。

### 為什麼送錯地方還能跑完

照著一次等待走（`wait_common`，`c/src/wait.c`）：

1. C++ 的 Consumer 發現 ring 是空的，讀出它以為的 `not_empty_epoch`，其實是 0x280，然後在 0x280 上 futex wait。
2. C 的 Producer 發布一筆，把 0x200 加一，對 0x200 做 futex wake。那裡沒有人在等。
3. Consumer 繼續睡，直到 50 毫秒的切片到期，futex 回 `ETIMEDOUT`。
4. 它回到迴圈開頭，重新檢查 tail，看到資料，繼續工作。

切片原本的用途是讓等待中的 worker 定期看控制 socket，知道對方有沒有死（D009）。它也順便成了安全網：任何遺失的喚醒，最多晚 50 毫秒就被補上。**安全網讓系統更可靠，也讓測試看不見錯誤。** Phase 3 的 U15 把切片拉長到 5 秒，就是為了不讓安全網幫忙，但 U15 兩端是同一個語言。

### 判定補上了什麼

資料正確不代表喚醒正確，要看等待是**怎麼結束**的。統計檔本來就記著 `futex_waits`（進入 futex 等待的次數）和 `slice_timeouts`（切片到期才結束的次數），只是沒有人看：

| T004 | Producer 的等待／逾時 | Consumer 的等待／逾時 |
|---|---|---|
| 正常的 C→C++ | 19,935／0 | 0／0 |
| 對調 epoch 之後 | 363／363 | 291／290 |

`wake_errors` 的規則是：逾時超過 1 次，而且超過等待次數的一半，就判失敗（[D010](../deviations.md#d010互通另查兩端的-engine-與喚醒方式)）。

為什麼不直接要求 0 次？因為一次逾時也可能只是系統剛好停頓了 50 毫秒。Phase 6 有一筆 chaos 案例在主機記憶體不足前後出現 8 次，原因至今沒有定論。**判定要能分開「系統慢了一下」和「協定錯了」**：前者零星發生，後者幾乎每次等待都是。代價是只等待一次就逾時的情況不會被抓到，所以同一個方向要有夠多的等待才有意義。Gate 那一次，每個配對的 Producer 至少等待 40,298 次、Consumer 至少 366 次，逾時都是 0；另外連跑 10 輪，也是 0。

## 另一個要先排除的假通過

還有一種更簡單的假通過：Controller 若忽略 `--consumer-exe`，兩端都啟動 C，上面所有判定照樣全過，報告卻寫著 C→C++。

所以 `interop_errors` 要求兩種證據一致：

- 統計檔的 `engine`。這個字串寫死在各語言自己的原始碼裡，別的語言的 worker 寫不出來。
- Controller 記下的執行檔路徑。

T021 的 Consumer 被 SIGKILL，來不及寫統計檔，只能看路徑。同一個 Controller、同樣的參數，在 T003 已證明會啟動指定的程式，所以這裡的推論有依據，但仍比直接證據弱一級。報告把這一點列在限制裡。

## 這些測試沒有證明什麼

- **只有這一台 x86-64 的 WSL2、這一組編譯器。** x86 的記憶體模型較強，少寫一個 release 或 acquire 不一定看得出來。memory ordering 的依據仍是 Phase 1 的模型與 Phase 2、6 的程式審讀。
- **沒有「新版配舊版」。** 兩邊都是 ABI 版本 1。版本不合時要拒絕，是由各自的單元測試驗證。
- **沒有在互通下重跑全部案例。** 100 組 chaos、syscall 掃描與 soak 仍只有同語言的結果。
- **喚醒的判定抓的是「幾乎每次都錯」。** 偶爾才發生的遺失喚醒，要靠模型檢查和長切片的測試。

## 對照程式回答問題

**兩套實作都通過自己的測試，為什麼還要互通測試？** 自己的測試只能證明內部一致。寫的一方和讀的一方用同一份錯誤的理解時，測試會全部通過。互通等於拿另一個獨立的實作來核對規格。

**為什麼不讓 C++ 直接 include C 的 header？** 那樣配置一定相同，也就不再是兩份獨立的證據。實際的產品多半應該共用；這裡刻意分開，目的是學習與驗證規格寫得夠不夠清楚。

**`static_assert(offsetof(...))` 還有用嗎？** 有。它擋下的是無意間的變動，例如加了一個欄位、換了編譯器或對齊設定。它擋不住一開始就看錯。

**futex 為什麼不能加 `FUTEX_PRIVATE_FLAG`？** 加了之後，核心找等待者用的 key 是「這個程序的位址空間加上虛擬位址」，只在同一個程序內有效。兩個程序就算剛好把 memfd 映射到相同的虛擬位址，位址空間也不同，仍然叫不醒對方。不加時，key 來自底層的共享檔案與其中的位置，兩個程序算出來一樣，跨程序、跨語言才對得上。

**兩種語言的 atomic 可以操作同一個變數嗎？** C 標準與 C++ 標準各自只定義自己的程式。這裡能成立，是因為兩邊都編譯成 x86-64 上相同寬度、自然對齊、lock-free 的指令，並在編譯期檢查 lock-free。這是平台上的保證，不是語言標準的保證，所以專案只宣稱支援這個平台。

**如果只能加一個互通案例，選哪一個？** 選會讓兩邊都真的睡著的，並檢查它們怎麼醒來。資料配置的錯誤幾乎任何案例都會立刻抓到；同步的錯誤會被安全網蓋住，最容易漏。

## 面試時可以怎麼講

- **情境**：同一份規格，我用 C 和 C++ 各寫一套共享記憶體 IPC，兩套互不連結，最後讓它們互相通訊。
- **發現**：32 個互通案例第一次就全過。我不確定它抓不抓得到錯，所以在副本裡把兩個 futex 欄位對調。大部分案例居然照樣通過，資料一筆不差，只是變慢。
- **根因**：等待有 50 毫秒的切片，本來是用來偵測對方死亡，結果也把遺失的喚醒補了回來。
- **修法與取捨**：改看等待是被叫醒還是逾時。不要求零逾時，因為系統停頓也會造成零星的逾時；用「超過一半」區分兩者。植入的兩種對調從此都被抓到，正確的版本另外連跑 10 輪、320 案，沒有誤判。
- **學到什麼**：有容錯機制的系統，測試要另外確認「容錯機制沒有在工作」。結果正確，不等於是用你以為的方式得到的。
