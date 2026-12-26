# 第 2 章　寫好了，對方還看不到

佇列放在一塊兩個程式都看得到的記憶體裡，這裡用兩格的來看。Producer 每寫好一格，就要改一次共用的 `tail`，告訴 Consumer 寫到哪裡了。

這一改不便宜。兩個程式在不同的 CPU 核心上跑，`tail` 所在的那一小塊快取要在兩個核心之間搬來搬去，每改一次就搬一次。所以可以先寫好幾格，最後改一次 `tail`，一起交出去。

這樣做以後，「寫好」和「交出去」就變成兩件事，中間那段時間最容易弄錯。

**[打開這一頁，按「下一步」看沒交就等會怎樣](https://jiachanggit.github.io/shm_ipc/steps.html#2)**

## 三個動作

Producer 送一筆，分成三步：

| 呼叫 | 做了什麼 |
|---|---|
| `ipc_send_claim` | 拿到一格空的，可以開始寫 |
| `ipc_send_stage` | 記下「又寫好一筆」，只有自己知道 |
| `ipc_send_flush` | 改共用的 `tail`，前面寫好的一次交出去 |

Consumer 也有對應的三步，方向相反，最後改的是 `head`：

| 呼叫 | 做了什麼 |
|---|---|
| `ipc_recv_peek` | 看到下一筆，可以開始讀 |
| `ipc_recv_defer` | 記下「又讀完一筆」，只有自己知道 |
| `ipc_recv_flush` | 改共用的 `head`，讀完的格子一次還回去 |

寫好兩筆還沒 `flush`，Consumer 來拿會收到 `WOULD_BLOCK`，意思是現在沒有。內容明明已經在記憶體裡了，可是 Consumer 只認 `tail`，不會去翻格子。它也不應該翻，因為那一格可能才寫到一半。

## 看得到 tail，就看得到內容

還有一件事要保證。Producer 先寫內容、再改 `tail`，可是編譯器和 CPU 都可能調換先後，讓 Consumer 先看到新的 `tail`，再讀到還沒寫好的內容。

所以改 `tail` 用 release，意思是在我之前寫的，不可以跑到我後面。Consumer 讀 `tail` 用 acquire，意思是看到這個新值以後，讀到的一定是已經寫好的內容。兩個要成對，少一個就沒有保證。

`head` 也一樣要成對。少了它，Producer 會以為格子還回來了，把新的內容蓋在 Consumer 還沒讀完的地方。

## 睡以前一定要先交

佇列有兩格，Producer 想湊滿三筆再交。它寫好兩筆，想寫第三筆，沒有格子了，就去睡，等 Consumer 還。可是前兩筆還沒交，Consumer 看到的是空的，也去睡，等 Producer 放。兩邊都照規矩來，卻一起睡死了。

第 1 章的模型裡也有這種寫法，叫 `no_autoflush`。只要一格、湊兩筆，走 20 種樣子就找到了。

所以這個引擎的等待函式，第一件事就是把手上的先交出去。Producer 等空位以前先交寫好的，Consumer 等資料以前先還讀完的，不用靠寫程式的人記得。

## 自己跑

網頁上的每一步，是這支小程式印出來的：

```bash
python3 -B scripts/build_all.py --engine c --preset release
build/c/release/ipc-steps wait
build/c/release/ipc-steps flush
```

每一行是一次呼叫。`wait` 最後兩行都是 `WOULD_BLOCK`，兩邊都在等。`flush` 的第 5 行，`staged` 從 2 變成 0，`tail` 從 0 變成 2，就是交出去的那一下。

格子的位置、每一格前面的 16 個 byte、當掉以後誰關哪個檔案，還有內容被對方亂改時怎麼辦，都在[證據](evidence.md#第-2-章)。內容在檢查和使用之間被改掉的那個錯，另外有[一篇](double-fetch.md)。
