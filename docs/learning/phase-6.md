# 第 6 章　誰負責收尾，寫在型別裡

C 版拿到一格以後，每一條離開的路都要記得交代那一格：

```c
status = ipc_send_claim(producer, &payload);
if (status != IPC_OK) return status;
if (fill(payload, &length) != 0) {
    ipc_send_cancel(producer);      /* 忘了這行，這一格就一直被占著 */
    return -1;
}
return ipc_send_commit(producer, length);
```

多一個中途離開的地方，就多一次忘記的機會。忘了 `cancel`，下次要拿格子會得到 `INVALID_STATE`，出錯的地方離真正忘記的那一行很遠。

C++ 版把「這一格現在歸我」做成一個物件，離開大括號時自動收尾。

```cpp
ipc::SendLease lease;
if (auto status = producer.claim(lease); status != ipc::Status::ok) return status;
if (!fill(lease.bytes(), length)) return ipc::Status::invalid_argument;  // 這裡會自動取消
return lease.commit(length);
```

這是同一份規格的第二次實作，沒有用到 C 版的任何程式。

## 自動收尾，要收成什麼樣子

![四種東西離開大括號時會發生什麼。要寫的格子，取消，當作沒寫。讀到的格子，記下讀完，還沒還給對方。檔案，關掉。共用記憶體，解除自己這邊的對應。](images/phase-6.svg)

寫到一半的格子，自動收尾是**取消**，不是送出去。會走到這裡，通常是中途出了錯，內容還不完整，對方不應該看到。

讀完的格子，自動收尾只是**記下讀完一筆**，還沒有還給 Producer。這和第 2 章的 `defer` 一樣，要自己呼叫 `flush_release()` 才真的還。改共用的數字會影響另一個程式，放在自動收尾裡，讀程式的人看不出來它在哪一行發生。

所以一眼看過去就知道，會影響對方的事，一定有一行明確的呼叫。

## 只能轉手，不能複製

檔案在程式裡只是一個整數。如果兩個物件都記著 5 號，兩個都會去關它。第一個關掉以後，Linux 可能馬上把 5 號給了另一個新開的檔案，第二次就關到別人的。

所以這些型別不准複製，只准移動。移動以後，原來的那個變成空的，永遠只有一個人負責關。

## 它管不到的事

- **被殺掉。** `SIGKILL` 來的時候什麼都不會執行，自動收尾也不會。這種情況還是靠第 4 章的做法，由 Linux 斷開連線，由 Controller 發現。
- **先後。** 格子是跟 Producer 借的，Producer 先消失，手上的格子就變成指向不存在的東西。C++ 不會幫忙檢查，要自己安排誰先宣告。

## 兩個版本看的是同一塊記憶體

C++ 有 `std::atomic`，可是不能直接把它放進共用的 header，因為標準沒有保證它在記憶體裡和一般的整數長得一樣，C 那邊可能就讀錯。這裡的 header 只放一般的整數，要讀寫時才用 `std::atomic_ref` 包起來，用完就丟。位置、大小、是不是真的不用鎖，都在編譯時檢查。

## 自己跑

```bash
python3 -B scripts/build_all.py --engine cpp --preset release
build/cpp/release/ipc-cpp-unit U7
```

`U7` 會故意拿了格子不送、讀了不還、把 Producer 移到另一個變數，再看共用的數字有沒有動。通過時印出 `PASS U7`。

C++ 版跑的案例、那一次五分鐘測試失敗的原因，還有記憶體不足時中斷的紀錄，都在[證據](evidence.md#第-6-章)。
