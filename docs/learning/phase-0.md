# Phase 0：先把環境與比較基準釘清楚

Phase 0 準備兩件事：確認這台機器具備後續開發的基本條件，以及建立共用測試向量。完成後可以開始驗證協定模型；共享記憶體佇列、futex 等待與跨程序故障處置，會在後續階段實作。

本頁保留 Phase 0 當時的環境探查紀錄。現行必要工具與主線範圍以 [開發環境](../development/README.md) 和 [PLAN §3](../PLAN.md) 為準；Rust 為選配，fan-in 已撤出主線。

這一階段最值得練習的是判讀證據。找得到編譯器、成功讀到版本、實際執行跨程序測試，各自回答不同問題。把這些層次分清楚，日後追查「編得過，為什麼還會卡住」才有可靠的起點。

## 從既有經驗接過來

你先前的 [Kernel_lab](https://github.com/JiaChangGit/Kernel_lab) 已整理字元裝置驅動、IPC 比較與迷你 Shell。當中幾個概念會在這裡重新遇到：

| 已接觸的主題 | 這次會往哪裡追 |
|---|---|
| `mmap` 與共享資料 | Producer／Consumer 各自有哪些寫入權限；另一端何時能看到完整訊息 |
| `fork`、`exec` 與 fd | 哪些描述元要繼承；哪個程序負責關閉；描述元外洩會怎樣影響死亡偵測 |
| ring buffer | 空、滿與發布中的資料如何區分；batch 如何影響發布與釋放 |
| 記憶體屏障 | 哪一筆寫入必須先於哪個狀態被觀察到；怎樣找出錯誤順序的反例 |
| benchmark | 如何固定工作負載、區分樣本集合，以及交代 WSL 排程對數值的影響 |

這次的主線是 Linux user space。程式透過 Linux API 建立共享區與等待機制；資料路徑與協定本身由三套獨立的 C11、C++20、Rust 實作負責。完整範圍與既定決策見 [PLAN.md §1–§4](../PLAN.md)。

## 先走一遍 Phase 0

開啟 WSL 的 Ubuntu-26.04，切到專案根目錄。以下以目前工作目錄為例：

```bash
cd ~/src/shm_ipc
python3 scripts/probe_environment.py
python3 scripts/ipc_pattern.py --selftest
```

兩個命令分別檢查環境與共用演算法。環境報告寫入 `reports/environment.json`；階段驗收紀錄由整合流程寫入 `reports/phase-0.json`，進度列在 `PROGRESS.md`。

第一個命令若回傳非零，先查看報告中的失敗項目。缺必要套件時，依報告提供的安裝方式處理，再重跑原命令。規格要求代理不自行使用 `sudo`。第二個命令若失敗，先比對規格公式、整數寬度、位元組順序與向量輸出，不要把預期值改成目前程式算出的值。

在 shell 內可以緊接著執行 `echo $?` 查看上一個命令的退出碼。退出碼 `0` 表示該命令所負責的檢查通過；它涵蓋的範圍仍取決於命令實際做了什麼。

## 為什麼程式要放在 WSL 的 Linux 檔案系統

repo 應放在 WSL 的 Linux 檔案系統；從 Windows 檔案總管存取時，顯示的路徑形式不同，不代表檔案移到了 Windows 磁碟。

規格要求不要放在 `/mnt/c`。建置會產生許多小檔案，檔案系統的權限、大小寫與跨系統存取行為也會影響工具的使用。把程式、建置與測試都留在同一個 Linux 環境，較容易重現問題。這項檢查本身沒有量測兩種檔案系統的效能差異。

從 PowerShell 啟動工具時，也應讓編譯與測試在 WSL 內執行。例如：

```powershell
python scripts/dev.py python3 -B scripts/probe_environment.py
```

看到 Windows 路徑不代表應該改用 Windows Python。先確認程式在哪個作業系統內執行，再判讀它找到的編譯器與資源。

## 環境探測實際證明了什麼

[probe_environment.py](../../scripts/probe_environment.py) 對照 [PLAN.md §3.1](../PLAN.md)，蒐集架構、位元組順序、頁面大小、CPU、記憶體、路徑與工具版本。

| 項目 | 規格條件 | 這項條件的用途 |
|---|---|---|
| CPU 架構 | x86-64 | 固定本專案支援範圍，避免把別的架構默默當成已支援 |
| 位元組順序 | little-endian | 讓不同 engine 用相同方式解讀 ABI 與 payload |
| 頁面大小 | 4096 bytes | 對齊固定大小的共享 header 與 mapping 假設 |
| CPU 數 | 至少 2 | 提供基本的雙端執行條件；仍須另外處理 affinity 與排程 |
| 可用記憶體 | 至少 2 GiB | 留出建置與一般測試所需的資源 |
| GCC | 至少 12 | 提供 C11 與 C++20 實作所需的編譯工具 |
| CMake | 至少 3.22 | 配合後續建置設定 |
| Python | 至少 3.10 | 執行參考演算法與測試 harness |
| Rust | stable，至少 1.75，含 cargo | 當時規劃的獨立 Rust engine；目前為選配 |

Clang／libFuzzer 的缺漏依規格處理為 fuzz 能力限制；其他選配工具的結果也應分開記錄。判讀時要看每一項的必要性與原因，不能只看報告裡是否出現 `missing`。

版本通過後，還有另一層問題：這個 Linux 執行環境是否真的允許需要的操作？[PLAN.md §3.4](../PLAN.md) 要求後續各語言提供 `probe --json`，驗證 memfd、seals、跨程序原子操作、shared futex 與 CPU affinity。這些能力必須靠實際程式測試。

例如，能讀到 `rustc --version` 並不能證明一個 Rust 原子欄位可以透過共享 mapping 正確地供兩個程序存取。`futex_waitv` 是否可用，也需要實際探測；它的結果會影響後續 fan-in 實驗的處置。Phase 0 的版本報告不會把這些能力列成已完成。

追程式時可以從 `main()` 進入 `collect()`，看它如何把必要條件、工具版本與選配能力分開。`tool_info()` 用 `--version` 檢查工具；`libfuzzer_info()` 則會在暫存目錄編譯並連結最小的 fuzz target。後者證明 libFuzzer runtime 可被連結，還沒有執行專案的 fuzz 測試。

Rust 工具的尋找另有一個實務細節：非登入的 WSL 程序可能沒有載入 `~/.cargo/env`。`resolve_tool()` 先找 PATH，再對 `rustc` 與 `cargo` 補找 `~/.cargo/bin`。報告保留尋找方式與實際執行路徑，讓「沒裝」與「PATH 沒帶到」可以分開處理。

## 為什麼先寫一份 Python 參考實作

三套 engine 各自實作核心，仍需要共同遵守資料格式與統計定義。若 C、C++、Rust 各寫一套測試產生器，再拿自己的產生器檢查自己的結果，同一個誤解可能同時出現在寫入端與檢查端。

[ipc_pattern.py](../../scripts/ipc_pattern.py) 把能獨立計算的小規則先做成參考：給定同樣的 seed、序號與 payload 上限，日後三個 engine 都應產生相同結果。這些結果稱為測試向量。向量只涵蓋指定輸入，完整性還要靠邊界案例與後續測試補上。

可以先個別印出三類結果，再看下文如何推導：

```bash
python3 scripts/ipc_pattern.py --seed 1 --seq 0 --max-payload 64
python3 scripts/ipc_pattern.py --histogram-vectors
python3 scripts/ipc_pattern.py --spin-vectors
```

第一個命令的預期輸出為 `len=64 fnv=183dda66b882c1ec`；後兩個命令輸出 JSON，方便與後續 engine 的結果逐欄比較。

在原始碼內依序找這幾個入口：

| 函式或型別 | 閱讀時要追的事情 |
|---|---|
| `main()` | 命令列選了哪個動作；輸入錯誤如何回傳非零 |
| `payload()` → `mix()` | 如何決定長度、放入前 16 bytes，再產生 pattern |
| `fnv1a64()` | 以整段 payload 計算摘要，每一步如何截斷為 u64 |
| `histogram_index()`／`histogram_low()` | 樣本如何映射到 bucket，以及 bucket 下界如何還原 |
| `AdaptiveSpin` | 等待次數與回饋分別修改哪些私有狀態 |
| `selftest()` | 哪些答案來自固定預期值，哪些檢查是在確認邊界一致性 |

### 追一筆 payload

以 `seed=1`、`seq=0`、`max_payload=64`、固定長度、`timestamp=0` 為例。先把 payload 分成三段：

| 位元組範圍 | 內容 | 這筆輸入的值 |
|---|---|---|
| `[0, 8)` | `seq`，u64 little-endian | 8 個 `00` |
| `[8, 16)` | `timestamp_ns`，u64 little-endian | 8 個 `00` |
| `[16, 64)` | 由 seed 與 seq 算出的 pattern | 6 個 8-byte 字 |

後半段的產生方式由 [PLAN.md §9.1](../PLAN.md) 定義。先計算 `base = mix(seed ^ mix(seq))`，第 `k` 個 8-byte 字再取 `mix(base + k)`，以 little-endian 寫入。`k` 從零開始；最後一個字若放不滿，就只保留需要的位元組。

這筆 payload 的長度應為 `64`，整段資料的 FNV-1a 64 應為 `183dda66b882c1ec`。這是規格給定的預期向量；實際是否吻合由 `--selftest` 的結果判定。

FNV 值是方便跨語言比對的摘要。雜湊相同不能作為資料永遠不會損壞的保證；後續 correctness workload 仍要檢查序號、長度與全部 payload bytes。

### C／C++ 容易忽略的整數語意

`mix` 的每一步都使用 64-bit 無號運算，溢位取模。Python 整數可繼續增長，因此參考實作必須在適當位置限制到 64 bits，才能得到與無號 C 整數一致的結果。

Rust 的一般整數運算則要留意編譯模式與溢位檢查；後續實作需把演算法要求的環繞運算寫清楚。這裡先建立相同輸入的答案，讓語言差異有具體的檢查依據。

little-endian 也屬於格式。若序號是 `1`，前八個位元組應為 `01 00 00 00 00 00 00 00`。直接把主機整數的記憶體表示複製出去，需要同時考慮本專案的架構限制、對齊與語言存取規則；不能只因為某一次在 x86 上吻合就省略格式定義。

### 可變長度為什麼包含 16-byte 下限

變長公式是：

```text
len = 16 + mix(base ^ 0x5851F42D4C957F2D) % (max_payload - 15)
```

餘數範圍從 `0` 到 `max_payload - 16`，加上 `16` 後，長度就在 `16` 到 `max_payload` 之間。即使 pattern 長度為零，序號與時間戳仍完整存在。

這裡的 `-15` 很容易被「整理」成 `-16`。這會改變除數與可能長度，也會讓跨語言結果不再一致。測試向量能直接揭露這類看起來合理、實際改動協定的修改。

## Histogram：固定空間如何保留延遲分布

延遲樣本會很多，逐筆保留會增加記憶體用量與量測干擾。規格把 u64 奈秒值映射到固定的 496 個 bucket，每個 bucket 只累計次數。

小於 `8` 的值各有一格。較大的值先依最高有效 bit 分區，再把同一個數量級分成八段。數值越大，每格涵蓋的範圍也越寬。

以 `1000 ns` 為例：

1. `floor(log2(1000)) = 9`，所以 `e=9`。
2. `(e-3)*8+8 = 56`。
3. `(1000 >> 6) & 7 = 7`。
4. `idx(1000) = 56+7 = 63`。
5. `low(63) = 960`；下一格的下界是 `1024`，因此第 63 格涵蓋 `960..1023 ns`。

把這格畫在 `960 ns` 的位置，代表使用 bucket 下界，並不代表每個樣本都恰好是 `960 ns`。日後估計 percentile 時，要把這種量化誤差說清楚。

規格另要求兩份 histogram：全部延遲樣本，以及該次讀取前剛從 futex wait 返回的樣本。第二份是全部樣本的子集合，不能直接相加當成總樣本數。它能協助觀察等待路徑，但仍不足以把每個延遲成分精確歸因給 kernel、排程器或程式碼。

## Spin：讓效能策略有一致的答案

Spin 是先在 user space 多檢查幾次條件，再決定是否進入等待。它可能換取較低的等待延遲，也會消耗 CPU，因此屬於可以量測比較的效能策略。正確的等待協定仍須在 spin 為零時成立。

[PLAN.md §7.6](../PLAN.md) 定義自適應演算法，起始上限 `L=256`，最小 `16`，最大 `16384`。每第 32 次等待使用一次最大上限做長探測；一般回饋則依實際用了多少次 spin 更新 `L`。

例如第一次在 `k=8` 時已滿足條件：

```text
L = (3*256 + (2*8 + 16)) / 4
  = 200
```

若下一次仍等不到條件，`L` 會減半成 `100`。運算中的除法採整數結果，並遵守最小與最大上限。三語言若在截斷或更新順序上不同，benchmark 實際採用的策略也會不同。

第 32 次的長探測只改變那一次回傳的 spin 上限，是否更新 `L` 仍由回饋規則決定。不要把一次長探測誤解為永久把一般上限改成最大值。

Phase 0 檢查的是這些數值規則。實際迴圈花多少時間、是否降低延遲，以及對吞吐量與 CPU 用量的影響，必須等 engine 與 benchmark 完成後量測。

## 失敗時怎麼縮小範圍

遇到類似現象時可先查下列證據。這些是預先整理的排查方式，不代表本專案曾發生該缺陷。

| 症狀 | 先查的證據 | 能區分原因的下一步 |
|---|---|---|
| 環境檢查找不到 GCC | 程式實際執行於 Windows 還是 WSL；PATH 與報告中的位置 | 在同一個 WSL shell 執行 `command -v gcc` 與 `gcc --version` |
| CMake 版本不足 | 報告中的路徑與版本 | 檢查是否同時安裝多份 CMake，再依 PATH 順序確認使用哪一份 |
| 同一筆 pattern 的長度正確、FNV 不同 | payload 前 16 bytes、mix 中間值、最後不足 8 bytes 的處理 | 從序號與時間戳開始逐段比對，縮到第一個不同的 byte |
| histogram 邊界只差一格 | `7/8`、`15/16`、`1023/1024` 等相鄰值 | 分別計算最高 bit、位移量與 bucket 下界，確認整數除法與索引 |
| spin 結果偶爾不同 | 等待次數 `w`、回饋前後的 `L`、`k` | 用相同事件序列重算，確認第 32 次長探測與回饋更新順序 |

修正後先重跑原本失敗的輸入，再跑整份 `--selftest`。如果只看到全部通過，卻沒有保留原始失敗的輸入與原因，下次很難判斷修正究竟改善了什麼。

## 預測練習

先自己推一次，再展開答案。這些題目用來確認推理過程，不影響階段驗收。

### 1. 只有工具版本通過，可以說 shared futex 已驗證嗎？

<details>
<summary>答案與檢查依據</summary>

還不行。工具版本說明後續可以使用哪些編譯工具；shared futex 必須靠另一個程序等待、另一端喚醒等實際測試確認。對照 [PLAN.md §3.4](../PLAN.md) 的 capability probe。

</details>

### 2. `seq=1` 的 payload 前八個 bytes 是什麼？

<details>
<summary>答案與檢查依據</summary>

`01 00 00 00 00 00 00 00`。格式是 u64 little-endian，最低位元組放在最前面；參考 [ipc_pattern.py](../../scripts/ipc_pattern.py) 的 payload 產生路徑。

</details>

### 3. `max_payload=64` 且啟用 varlen，最短與最長可能是多少？

<details>
<summary>答案與檢查依據</summary>

最短 `16`，最長 `64`。除數是 `64-15=49`，餘數範圍 `0..48`，再加 `16`。某一個 seed／seq 是否剛好產生端點值，要另外計算，範圍推導不代表每組小型測試都會碰到端點。

</details>

### 4. `1000 ns` 落在第 63 格，可以還原成原本的樣本嗎？

<details>
<summary>答案與檢查依據</summary>

只能知道它落在 `960..1023 ns` 的區間。Histogram 保留各區間次數，沒有保留每筆原始數值。對照 [PLAN.md §9.6](../PLAN.md) 的 `idx` 與 `low`。

</details>

### 5. 把 spin 上限加大後測試不再卡住，可以當成正確性修正嗎？

<details>
<summary>答案與檢查依據</summary>

需要繼續追查。加大 spin 會改變排程與事件交錯，可能讓丟失喚醒的窗口較難遇到。規格要求先找 root cause，後續還會用模型與注入測試檢查等待協定；參考 [PLAN.md §0、§7、§16](../PLAN.md)。

</details>

## 面試時如何交代這一階段

可以從具體問題開始：「三種語言各寫一套共享記憶體 IPC，怎麼避免測試工具本身也各說各話？」接著說明你先固定 payload 格式、整數語意、golden vectors、histogram 與 spin 更新規則，再由不同語言實作去比對同一組答案。

被問到目前完成範圍時，拿出 `reports/environment.json` 與 `reports/phase-0.json`，指出實際執行的命令、失敗或略過項目，以及下一階段要驗證的性質。共享記憶體可見性、等待協定與 crash cleanup 的證據，要等對應實作與測試完成後再補。

若面試官追問「測試都過了，能證明什麼」，就回到每種檢查的範圍：環境探測核對前提；golden vectors 檢查指定輸入的結果；模型檢查會窮舉限定參數下的狀態；實機測試觀察特定環境中的執行。清楚說出限制，也是工程判斷的一部分。
