# 第 4 章　怎樣才算真的結束

前面都是兩個程式互相傳資料。真的跑起來還有第三個，叫 Controller。它開啟另外兩個（合稱 worker），等它們做完，最後說這一輪成功還是失敗。

難的是最後那一句。Producer 不見了，可能是做完下班，也可能是被殺掉。Controller 看到的都是「它不在了」。

**[打開這一頁，按「下一步」看兩種結束差在哪裡](https://jiachanggit.github.io/shm_ipc/steps.html#4)**

## 三件事，每一件只說明一部分

| Controller 知道的 | 只能說明 |
|---|---|
| Producer 說「我做完了」 | 不會再有新資料。不知道它等一下會不會出事 |
| 它的連線斷了 | 它不在了。不知道是怎麼走的 |
| Linux 說結束碼是 0 | 它是自己正常結束的。不知道資料有沒有讀完 |

所以三件都要看到，而且 Producer 和 Consumer 都要，這一輪才算成功。

先說做完，接著才當掉，是會發生的。測試裡有一個故意這樣寫的 worker，先說做完，再用結束碼 7 離開。只看第一件事就會把它算成成功。

## Producer 走了，資料還沒讀完

Producer 說做完的時候，佇列裡常常還有幾筆。Controller 這時把共用記憶體裡的 `state` 改成 `DRAINING`，意思是不會有新的了，剩下的讀完就停。

Consumer 看到佇列是空的，要再看 `state`。還是 `RUNNING`，就是暫時沒有，繼續等。已經是 `DRAINING`，才是真的沒有了。

看的先後也有規定，要先讀 `state`，再讀 `tail`。反過來的話，可能先看到舊的 `tail`，以為空了。Producer 趁這時候放最後一筆，Controller 接著改 `state`。Consumer 再看到 `DRAINING`，就提早走了，漏掉最後一筆。第 1 章的模型裡有這種寫法，叫 `eos_tail_then_state`，收到 1 筆就走，其實有 2 筆。

共用記憶體不屬於任何一個程式，還有人在用就不會消失。所以 Producer 離開以後，它放的資料都還在。

## 中途被殺掉

```bash
python3 -B scripts/build_all.py --engine c --preset release
build/c/release/ipc-c run --messages 100000 --crash-at producer:AFTER_TAIL_PUBLISH:500 --out-dir /tmp/crash-1
```

這會讓 Producer 在交出第 500 筆之後馬上殺掉自己。畫面印出 `RESULT status=ABORTED`，結束碼是 2。

Controller 和每個 worker 之間有一條 socket。程式不管怎麼死，Linux 都會把它開的檔案關掉，那條 socket 就斷了。還沒說「做完了」就斷，Controller 就知道是出事。

接著 Controller 把 `state` 改成 `ABORTED`，把可能在睡的都叫醒，給兩秒自己離開，還不走就殺掉。

反過來，Controller 自己也可能被殺掉。worker 一開始就先跟 Linux 登記，父程序一死就把我也殺掉。沒有這一步，就會留下兩個沒人管的程式。

## 不修，重開一輪

當掉的地方可能在寫到一半，可能剛交出去還沒叫人，也可能讀完了還沒還。要修，得先能確定它停在哪一步，而這通常沒有辦法知道。

所以這裡不修，也不說哪幾筆有送到。那塊記憶體整個丟掉，要繼續就開新的一輪。這樣換來一件簡單的事，沒有人需要處理「半壞」的狀態。

啟動時檔案怎麼交給 worker、控制訊息的格式、各種結束原因的代號，在[證據](evidence.md#第-4-章)。收到「開始」時工作已經做完的那個漏洞，另外有[一篇](mistakes/late-start.md)。
