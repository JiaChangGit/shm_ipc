# 第 7 章　兩個版本各自都對，接在一起才錯

C 版自己送、自己收，幾百個案例都過了。C++ 版也是。這一章讓 C 送、C++ 收，再反過來。

兩邊的程式一行都不用改，它們靠的只有同一份規格。所以這裡真正要測的是，兩個人讀同一份規格，讀出來的意思一不一樣。

## 看反了，自己測不出來

規格說每一格前面有一個長度，從第 8 個 byte 開始放，第 12 個 byte 開始的地方保留不用。假設寫 C++ 的人看反了，把長度放在第 12 個。

2026-12-12 在一份副本裡真的這樣改，再跑所有測試：

| 測試 | 結果 |
|---|---|
| C++ 的單元測試 | 22 個全過 |
| C++ 自己送、自己收 | 37 個全過 |
| C 配 C、C++ 配 C++ | 16 個全過 |
| 一邊 C、一邊 C++ | 16 個全部失敗 |

C++ 寫在第 12 個，也從第 12 個讀，兩邊錯得一樣，資料就是對的。C 寫在第 8 個，C++ 去第 12 個讀，讀到 0，第一筆就停了。

程式裡其實有編譯時的檢查，寫著「長度一定要在這個位置」。可是那一行也是同一個人寫的，看反了就一起寫反。它擋得住不小心改到，擋不住一開始就看錯。

![C++ 把長度寫在第 12 個 byte，也從第 12 個讀，所以對。C 寫在第 8 個，C++ 從第 12 個讀，讀到 0，才發現錯。](images/phase-7.svg)

這也是兩個版本完全不共用程式碼的原因。共用一個 header 檔當然省事，做產品也應該這樣。在這裡分開寫，才有機會發現規格哪裡會讓人看錯。

## 另一種錯，連接在一起也看不出來

長度錯了，馬上就停。叫醒的位置錯了，會好好地跑完。

佇列旁邊有兩個 `epoch`，一個用來等資料，一個用來等空位。把 C++ 版的這兩個對調，C 放好資料去叫第一個，C++ 卻睡在第二個旁邊，永遠叫不到。

結果 20,000 筆全部收到，內容都對，結束碼 0，只是從 4 秒變成 18 秒。第 3 章說過，睡的人每 50 毫秒會自己起來一次，這個保護把錯誤蓋住了。

現在多看兩個數字，一共睡了幾次，其中幾次是時間到了自己起來的。正常的那一輪，Producer 睡了 19,936 次，自己起來 0 次。對調以後睡 355 次，355 次都是自己起來的。超過一半是自己起來的，就算失敗。

沒有規定一定要 0 次，因為電腦偶爾停頓一下，也會剛好睡到時間。完整的經過在[門鈴接反了，包裹照樣收得到](mistakes/wrong-bell.md)。

## 自己跑

先跑沒有改過的，約 35 秒，要看到 `passed=32`。四種搭配，每種四個案例，兩種叫醒的方式：

```bash
python3 -B scripts/build_all.py --engine c --preset release
python3 -B scripts/build_all.py --engine cpp --preset release
python3 -B scripts/test_all.py --suite interop
```

## 自己把它接反

約一分鐘，在暫存的資料夾裡改，不會動到你的檔案：

```bash
D=$(mktemp -d /tmp/ipc-swap.XXXXXX)
git archive HEAD | tar -x -C "$D"
cd "$D"
sed -i 's/not_empty_epoch/SWAP/g; s/not_full_epoch/not_empty_epoch/g; s/SWAP/not_full_epoch/g' cpp/src/layout.hpp
python3 -B scripts/build_all.py --engine c --preset release
python3 -B scripts/build_all.py --engine cpp --preset release
python3 -B scripts/test_all.py --suite interop --case 'T040-c-cpp-T004'
```

最後一行會失敗，說幾乎每一次等待都是時間到了才結束。看完用 `cd -` 回到原本的資料夾。

這些只在一台 x86 的電腦上跑過。x86 對先後順序管得比較嚴，換成 ARM，少寫一個 release 可能就會出事，那邊還沒有試過。

兩邊靠哪五份約定合作、判定的規則和沒有涵蓋的範圍在[證據](evidence.md#第-7-章)。
