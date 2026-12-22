# Shared-memory IPC engine

Linux 上兩個程序用共享記憶體傳訊息的引擎：單一寫入者、單一讀取者的環形佇列，用 futex 等待，當掉之後不留殘餘。同一份規格用 C11 與 C++20 各實作一次，兩套互不連結，但可以互相通訊。

這是學習與面試展示用的專案，重點是把跨程序同步、資源回收與驗證方法講清楚，不是要取代現成的 IPC 函式庫。

## 快速開始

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

## 這個專案展示什麼

| 題目 | 做法 | 證據 |
|---|---|---|
| 避免漏掉喚醒 | 先用模型走遍等待協定的交錯，再寫 futex 程式 | [模型](model/README.md)、[Phase 1 報告](reports/phase-1.json) |
| 當掉之後收得乾淨 | 每輪作廢重來；記憶體沒有名字，由核心回收 | 當機與系統呼叫注入：[C](reports/phase-5.json)、[C++](reports/phase-6.json) |
| 不相信對方 | 每個共享欄位只讀一次，檢查後才用；memfd 加 seal | 竄改測試與 fuzz：[Phase 5 報告](reports/phase-5.json) |
| 兩套實作理解一致 | C 與 C++ 四種配對，32 個案例 | [Phase 7 報告](reports/phase-7.json) |
| 測試本身抓得到錯 | 故意改壞配置，確認測試會失敗；因此補上一條判定 | [D010](docs/deviations.md#d010互通另查兩端的-engine-與喚醒方式) |
| 數字可以追溯 | 24 次量測不挑樣本，報告可逐位元組重生 | [效能觀察值](bench/report/report.md) |

想知道為什麼這樣設計，看[設計說明](docs/design-notes.md)。

## 保證與不保證

- 正常結束時，Producer 送出的每一筆都由 Consumer 依序收到一次。**當掉的那一輪不保證送達**，不提供 exactly-once，也不修復舊的 session。
- **只支援 x86-64 little-endian 的 Linux。** C 與 C++ 的互通只在這個平台驗證過。
- 對不可信的對端，只保證 [PLAN §6.5](docs/PLAN.md) 列出的條件，例如不越界、不寫爆 buffer。**惡意的對端可以讓你一直等。**
- 模型只涵蓋實際走過的小參數，以及簡化的 SC 與 x86-TSO；原生測試也不能證明任意排程或弱記憶體順序都正確。
- always 模式每次發布都會呼叫 futex wake；poll 模式的 try 操作不會進入 futex。**會等待的 API 不宣稱 lock-free。**
- 效能數字來自一台 WSL2 筆電，只供同一環境內比較，不代表其他硬體，也不用來比較語言。

## 進度

Phase 0–9 已完成，逐項狀態見 [PROGRESS.md](PROGRESS.md)。報告保留了實際的失敗、修正與重驗範圍。Rust 是選配，沒有開始。

## 從哪裡讀起

1. [設計說明](docs/design-notes.md)：全貌、關鍵決定與界線。
2. [Phase 帶讀](docs/learning/README.md)：照著程式一步步追，從模型到量測。
3. [規格](docs/PLAN.md)與[規格修正紀錄](docs/deviations.md)：完整定義，以及哪些地方改過、為什麼。
4. [命令索引](SCRIPTS.md)、[開發環境](docs/development/README.md)、[參考資料](REFERENCE.md)：需要時再查。

要接著開發，從 [HANDOFF.md](HANDOFF.md) 開始。

## 授權

[MIT](LICENSE)。

## 關於 AI 工具

程式、測試與文件大多由 AI 程式助理在作者的規劃下撰寫。作者決定範圍與設計取捨、核准每個階段，並決定什麼時候公開。
