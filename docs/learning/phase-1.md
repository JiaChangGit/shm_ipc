# 第 1 章　兩邊都寫了，兩邊都看到舊的

佇列滿了，Producer 想睡一下，等 Consumer 還格子。為了不要每次還格子都白叫一聲，兩邊約好：

- Producer 睡以前，先把 `waiters` 改成 1，登記「我在等」，再看一次有沒有空位。
- Consumer 還格子時，先改 `head`，再看 `waiters`。是 1 才叫人。

兩邊都是先寫自己的，再讀對方的。想起來很安全，不管誰快誰慢，總有一邊會看到對方。

**[打開這一頁，按「下一步」看錯的和對的差在哪裡](https://jiachanggit.github.io/shm_ipc/steps.html#1)**

## 寫了，還沒到

CPU 核心寫記憶體時，不會停下來等寫完。值先放進核心自己的一個小隊伍，叫 store buffer，過一會兒才真的進到記憶體。自己讀得到自己剛寫的，別的核心讀不到。

所以兩邊可以同時發生這種事。Producer 的「我在等」還在它的隊伍裡，Consumer 的「還了一格」也還在它的隊伍裡，兩邊都去讀記憶體，讀到的都是舊的。Producer 以為還是滿的，就睡了。Consumer 以為沒有人在等，就不叫。格子空著，再也沒有人會叫醒 Producer。

C11 的 release 和 acquire 擋不住這種情況。它們管的是「看到這個新值的人，也看得到之前寫的東西」，沒有管「我寫完以後，要等別人看得到，才可以去讀別的」。

要改用 `memory_order_seq_cst`。四個讀寫都這樣標，就等於排成一條所有人都同意的先後順序，至少有一邊排在後面，會看到對方。在 x86 上，編譯器會把那個寫換成 `xchg` 指令，它會等自己的隊伍清空才往下走。

## 這種錯，真的 CPU 上有多常見

```bash
python3 -B scripts/build_all.py --engine c --preset release
build/c/release/ipc-store-buffer
```

兩條執行緒各寫一個變數，再去讀對方的，跑一百萬回合。2026-12-26 在一台 x86 筆電上跑了三次，其中一次是這樣：

```text
release/acquire: 73393 of 1000000 rounds, both sides read the old value
seq_cst:         0 of 1000000 rounds, both sides read the old value
```

三次分別是 34190、73393、74288。這是把兩邊故意擠在一起才有的次數。放進真的佇列裡，兩邊要剛好同時走到那幾行，可能跑一個星期都沒事，然後卡住一次，再也重現不了。

## 讓程式把每一種先後都走過

靠多跑幾次抓不到這種錯，所以另外寫了一個小模型，[model/check.py](../../model/check.py)。裡面沒有真的記憶體，只有幾個數字，加上每個程式各走到哪一行。每一步只准做一次共用讀寫，或是讓隊伍裡最舊的一個值進到記憶體。

它從開頭出發，把「下一步換誰」的每一種可能都走一遍，走過的樣子不重走。只要找到一個樣子，還有人沒做完，卻沒有任何一步可以走，就是大家都睡死了。這時它把走法一步一步印出來：

```text
$ python3 -B model/check.py --variant cond_plain_store --memory-model TSO --capacity 1 --messages 2 --batch 1
...
019 C.store head=1; release
020 C.store_buffer_flush head=1
021 C.load nf_waiters=0; skip notify
022 P.store_buffer_flush nf_waiters=1
023 P.futex_wait nf_epoch expected=0 actual=0; sleep
```

`TSO` 是 x86 這種「寫的要排隊，讀的不用等」的規則。把 `cond_plain_store` 換成 `cond_seqcst`，它走完 3,946 種樣子，找不到會睡死的。

## 故意寫錯的，也要抓得到

全部通過也可能是檢查的程式自己瞎了。所以一起跑的還有幾種故意寫錯的版本，像是少看一次、順序對調、手上有資料卻沒交出去就睡。`--all` 一共 25 個案例，對的要通過，錯的一定要找到走法，少一個都算失敗。跑完不到一秒。

這個模型只有一到兩格、兩到三筆訊息。它說明約定本身沒有漏洞，沒有檢查 C 程式有沒有照著寫，那是後面幾章的事。

另外幾個反例和模型的規則在[證據](evidence.md#第-1-章)。
