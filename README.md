# Shared-memory IPC engine

A message queue between two Linux processes. The messages live in a piece of memory that both processes can see, so passing one on needs no copy through the kernel.
The same specification is written twice, in C11 and in C++20. The two versions share no code, yet each can talk to the other.
This README explains the idea for newcomers in Traditional Chinese; the [key-points report](docs/key-points.md) is the short technical version.

---

這是一個讓兩個 Linux 程式互相傳訊息的小引擎，用來學三件事：兩個程式怎麼共用一塊記憶體、怎麼等對方，以及其中一個突然當掉時怎麼收拾。

先玩比先讀容易懂。[這一頁](https://jiachanggit.github.io/shm_ipc/)讓你決定兩個程式誰先走一步，走錯順序，資料就會亂掉；再換成有保護的走一次，看差在哪裡。手機也可以玩。

想直接看設計取捨和量測結果，讀[重點報告](docs/key-points.md)。

## 先想像一個取餐架

廚房做好餐點，放到架子上；外場從架子拿走。架子的格數固定，用完的格子可以再放，兩邊都照順序來。

這個引擎做的就是同一件事：

```mermaid
flowchart LR
    P["① 寫入者<br/>（廚房）"] -->|② 放進下一格| R["共享記憶體<br/>（取餐架，固定幾格）"]
    R -->|③ 照順序拿走| C["讀取者<br/>（外場）"]
    C -.->|④ 這一格空出來了| P
    K["⑤ 管理者<br/>開門、關門、收拾"] --- R
```

1. 寫入者是一個程式，負責產生訊息。
2. 它把訊息放進架子的下一格，再把「放到第幾格」這個數字往前推。
3. 讀取者是另一個程式，看到數字變了，就照順序拿走。
4. 拿走之後，把「拿到第幾格」往前推，寫入者才能重複使用那一格。
5. 第三個程式負責開始和結束，不碰訊息內容。

為什麼不用一般的方法傳？pipe 和 socket 傳訊息時，資料要先複製進核心，再複製出來。共享記憶體是兩個程式直接看同一塊記憶體，省掉這兩次複製，代價是**兩邊要自己約好誰能動哪一格**。整個專案都在處理這個約定。

## 三個容易出錯的地方

「睡過頭」和「對方可能亂寫」可以在[網頁](https://jiachanggit.github.io/shm_ipc/)上自己走一次。

**睡過頭。** 架子空了，讀取者決定去睡，等人叫。就在它睡著之前的一瞬間，寫入者放了一份餐並喊了一聲。沒有人聽到，讀取者接著睡著，再也沒有人叫它。解法是睡之前先記下一個號碼，睡的時候請 Linux 核心確認「號碼沒變才讓我睡」；寫入者每次放東西都先改號碼，再喊人。這種核心功能叫 futex。

**有人突然當掉。** 程式可能在任何一步消失，留下寫到一半的格子。這裡的做法是整輪作廢，重新開一塊新的，不去猜它停在哪裡。那塊記憶體沒有名字，用它的程式都結束後，核心會自己收走，不會有東西留在系統裡。

**對方可能亂寫。** 兩個程式看的是同一塊記憶體，其中一個有 bug，另一個就會讀到奇怪的數字。所以每個共用的數字只讀一次，記下來、檢查過，之後只用記下來的那一份。這件事比看起來難，[有一課專門講它](docs/learning/double-fetch.md)，6 秒就能看到出錯的樣子。

## 自己跑一次

需要 x86-64 的 Linux 或 WSL2、GCC／G++ 12 以上、CMake 3.22 以上、Ninja、Python 3.10 以上。專案要放在 Linux 的檔案系統，不要放在 `/mnt/c`。

2026-12-15 在 Ubuntu 26.04 與 Debian 12 的空容器裡，照這一節從頭做過。Ubuntu 22.04 的 `build-essential` 裝到的是 GCC 11，太舊；要另外裝 `gcc-12` 與 `g++-12`，並設成預設。

```bash
git clone https://github.com/JiaChangGit/shm_ipc.git
cd shm_ipc
python3 -B scripts/probe_environment.py --output /tmp/shm_ipc-environment.json
python3 -B scripts/build_all.py --engine c --preset release
python3 -B scripts/build_all.py --engine cpp --preset release
```

`probe_environment.py` 第一行印出 `PASS` 就可以繼續；缺套件時它會列出安裝指令，不會自己安裝。兩套合計約十秒到一分鐘，看機器而定。

確認兩套實作都能用，再讓它們互相通訊（smoke 各幾秒，互通約 35 秒）：

```bash
python3 -B scripts/test_all.py --engine c --suite smoke
python3 -B scripts/test_all.py --engine cpp --suite smoke
python3 -B scripts/test_all.py --suite interop
```

三個命令的最後一行應分別是 `passed=12`、`passed=12`、`passed=32`，而且 `failed=0`。

自己傳一次，看結果（`--out-dir` 每次要用新的目錄）：

```bash
D=$(mktemp -d)
build/c/release/ipc-c run --messages 100000 --varlen --notify cond --out-dir "$D/run"
python3 -m json.tool "$D/run/consumer.s0.json" | head -30
```

由保存的原始資料重新產生效能報告，確認和 repo 裡的一模一樣：

```bash
D=$(mktemp -d)
tar -xzf reports/phase-8/evidence/raw.tar.gz -C "$D"
python3 -B scripts/analyze_results.py --input "$D/showcase" --output "$D/report"
cmp "$D/report/report.md" bench/report/report.md && echo identical
```

看 `consumer.s0.json` 的三個欄位：`count` 是收到幾筆，`verify` 裡的 `gaps` 是少了幾筆（應該是 0），`futex_waits` 是睡了幾次。再把 `--notify cond` 換成 `--notify always` 跑一次，比較兩次 `producer.s0.json` 的 `futex_wakes`：前者只在對方睡著時才喊人，後者每放一筆就喊一次。

## 名詞

| 名詞 | 白話 |
|---|---|
| process | 正在執行的程式。每個 process 平常只看得到自己的記憶體 |
| 共享記憶體 | 核心把同一塊記憶體同時放進兩個 process 的視野 |
| ring buffer（環形佇列） | 固定幾格，用到最後一格就繞回第一格 |
| futex | 「數字沒變才讓我睡」的核心功能，用來等別的程式 |
| memfd | 沒有名字的共享記憶體，沒有人用就自動消失 |
| lost wakeup | 上面說的「睡過頭」：喚醒發生在睡著之前，沒有人收到 |

## 接著讀什麼

1. [自己決定誰先走](https://jiachanggit.github.io/shm_ipc/)：三種狀況，各有沒保護和有保護的版本。想在自己的電腦上重錄，看[命令索引](SCRIPTS.md#網頁)。
2. [九章教材](docs/learning/README.md)：一章講一件事，幾分鐘讀完，都有命令可以跟著跑。第一次看，從第 2 章開始比較容易。其中三章可以[一步一步看](https://jiachanggit.github.io/shm_ipc/steps.html)。想先看一個完整的小實驗，讀[檢查過的數字，用的時候被改掉了](docs/learning/double-fetch.md)。
3. [重點報告](docs/key-points.md)：設計決定、量到的數字、保證到哪裡。
4. [設計說明](docs/design-notes.md)：每個關鍵決定的完整理由。
5. [規格](docs/PLAN.md)、[規格修正紀錄](docs/deviations.md)、[命令索引](SCRIPTS.md)、[參考資料](REFERENCE.md)：需要時再查。要接著開發，看 [HANDOFF.md](HANDOFF.md) 與 [PROGRESS.md](PROGRESS.md)。

## 使用前要知道

這是學習用的專案，不是用來取代現成的 IPC 函式庫。只支援 x86-64 的 Linux，一邊一個程式。其中一邊當掉時，那一輪沒送完的訊息不會補送。完整的界線在[重點報告](docs/key-points.md#保證到哪裡)。

## 授權

[MIT](LICENSE)。

## 關於 AI 工具

程式、測試與文件大多由 AI 程式助理在作者的規劃下撰寫。作者決定範圍與設計取捨、核准每個階段，並決定什麼時候公開。
