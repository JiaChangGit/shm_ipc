# 等待協定的有限狀態模型

這裡把 [PLAN §16](../docs/PLAN.md) 的 Producer、Consumer 與 Controller 拆成可交錯的步驟，在寫 futex 等待程式之前檢查協定。它只使用 Python 標準函式庫，不會啟動 IPC 引擎或呼叫 futex。

## 執行

在專案根目錄的 WSL/Linux 執行：

```bash
python3 -B model/check.py --all
python3 -B model/check.py --all --output reports/phase-1-model.json
```

`--all` 執行 25 組案例：`always`、`cond_seqcst` 各在 SC／TSO 下窮舉三組 `(capacity, M, B)`，再對四種錯誤變體各跑三組參數，最後檢查 `no_autoflush` 的 `(1, 2, 2)`。案例依次執行；沒有抽樣或隨機排程。

本階段的[驗收報告](../reports/phase-1.json)與[完整模型結果](../reports/phase-1-model.json)保留實際參數、狀態數和反例。修改模型後需重跑，舊報告不代表新版本已通過。

查看單一反例：

```bash
python3 -B model/check.py --variant cond_plain_store --memory-model TSO
python3 -B model/check.py --variant eos_tail_then_state --memory-model SC
python3 -B model/check.py --variant no_autoflush --capacity 1 --messages 2 --batch 2
```

每個案例列出變體、記憶體模型、參數、已發現的狀態數與實際結論。找到錯誤後印出當前 DFS 路徑上的真實操作；這是可重現的反例，但不承諾是最短反例。加 `--json` 可將完整結果與失敗時的最後狀態寫到 stdout；`--output PATH` 可另外保存同一份 JSON。

`result` 是模型實際探索得到的結論；`expected` 只用於事後比對，不能改變轉移或搜尋結果。表列的錯誤變體找到 `FAIL` 時，整個驗收命令仍回傳 0，表示 checker 成功抓到預期錯誤。任何表列結論不符，命令回傳 1。

自訂參數不一定有規格預期。此時 `expected`、`matched` 是 `null`，只有實際結果為 `PASS` 才回傳 0；若要檢查自訂的負向案例，可明寫 `--expect FAIL`。例如，同一個 `cond_plain_store` 在 SC 下可通過，`no_autoflush` 在 batch 1 下也可通過；工具不會依變體名稱直接判失敗。

## 一步代表什麼

[check.py](check.py) 的 `Actor.pc` 記錄下一個步驟，`State` 包含全域記憶體、三個 actor 與各自的 store buffer。每個轉移最多執行一次共享記憶體存取；分支計算與私有計數可在同一步完成。checker 的不變量觀察不屬於 actor 的額外 load。

| 操作 | SC | 此模型的 TSO |
|---|---|---|
| 一般 store | 立即寫入全域 | 加入自己的 FIFO buffer |
| load | 讀全域 | 先找自己 buffer 中同址的最新值，再讀全域 |
| buffer 傳播 | 沒有 buffer | 排程器可單獨選擇任一 actor，僅清最舊一筆 |
| seq_cst store、fetch_add | 原子執行 | 自己 buffer 清空後才能執行 |
| futex wait／wake | 原子執行 | 自己 buffer 清空後才能執行 |

需要清 buffer 的操作不會在一步內強制清空它。其他 actor 可以插在多次傳播之間執行，actor 結束後尚未傳播的 store 也仍可被排程。只有三個 actor 全部結束且 buffer 全空，才算完整終態。

`futex_wait` 比對值與入睡是一個不可分割步驟；值不同就走 EAGAIN 的路徑。wake 只喚醒當時已睡在對應 word 的 actor，不會替未來的 waiter 保留通知。模型沒有 timeout，也沒有注入 spurious wakeup；目的是讓切片逾時無法掩蓋 lost wakeup。

Controller 等待 `p_done` 使用有條件的 await：讀到 0 時不能推進，讀到 1 才進入設 DRAINING 的步驟。這省略沒有進展的忙輪詢，避免把兩端都睡死的狀態誤認成仍可繼續執行。

## 搜尋與性質

`explore` 使用 DFS 與可 hash 的不可變狀態去重。它檢查：

- 沒有任何可執行轉移時，是否為完整終態；否則回報 deadlock。
- Consumer 一進入 END，已接收數量是否等於 M；每次讀 slot 同時驗證其序號恰為下一筆預期值。
- Producer 寫 slot 時該位置是否已釋放；Consumer 讀 slot 時該位置是否已發布。
- 共享的 `tail - head` 是否維持在容量範圍內。

已發現反例就停止該案例，不需繼續窮舉來證明它會失敗。`exhaustive: true` 只用於走完全部可達狀態且未找到問題的 PASS。預設每個案例最多發現 1,000,000 個狀態；超過 `--max-states` 時回報 `INCOMPLETE` 並回傳非零，不能拿來當 PASS。狀態數上限不是作業系統層級的記憶體或執行時間隔離。

## 驗證邊界

slot 只保存抽象序號，沒有模擬 payload byte、ABI、防惡意內容、crash、syscall 失敗或真實 Linux 排程。Consumer 逐筆 release，因此 deferred 不會累積；`no_autoflush` 主要檢查 Producer 持有 staged 訊息時的等待死結，沒有宣稱窮舉 Consumer batch 的所有組合。

模型從 RUNNING 開始，只包含正常傳輸與轉入 DRAINING 的路徑。SC／FIFO-TSO 是規格指定的小模型，不能當成 C11、C++20、Rust 記憶體模型的完整證明，也沒有檢查排程公平性、無限 livelock 或任意容量與訊息數的普遍性質。之後的 loom、GenMC 與實際故障測試仍有各自的工作。
