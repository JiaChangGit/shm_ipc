# Shared-Memory IPC Engine：權威規格與開發計畫

C11／C++20 獨立實作 · x86-64 Linux user space · WSL2 可重跑

修訂：2026-11-19。Phase 0–8 已完成；後續主線見 §15。Rust 為選配，不是主線完成條件（D008）。

> 本檔是唯一權威規格。先讀 [交接入口](../HANDOFF.md) 與 [進度](../PROGRESS.md)，再讀 §0、§15 當前 Phase 及其「讀」欄列出的章節；不預設讀完整規格或歷史報告。

---

## 0. Claude Code 工作規則

### 0.1 優先順序（不可更動）

Correctness → Liveness / Crash 邊界 → Reproducibility → Performance → Experiments。

### 0.2 每個 Phase 的固定流程

1. 讀 `PROGRESS.md`，確認前一個 Phase 是 `PASS`（或規格允許的 `SKIPPED`），否則先處理前一個。
2. 讀 §15 該 Phase 的「讀 / 建立 / Gate」。
3. 只實作該 Phase 列出的內容，不預做後面 Phase 的東西。
4. 執行 Gate 指令，把**實際輸出**寫進 `reports/phase-<N>.json`（§0.4）。
5. Gate 全過才把 `PROGRESS.md` 更新為 `PASS`，`git commit`（訊息寫修改原因），打 tag `phase-<N>`。
6. Gate 失敗：找 root cause 再修。禁止用加大 sleep / retry / timeout 讓測試變綠。

### 0.3 硬性規則

- R1 **不擴張範圍**：§1.2 的 Non-Goals 一律不做。
- R2 **C／C++ 核心互不依賴**：不得跨語言 FFI、不得 link 另一語言的 library。共用的只有本檔、test vectors、Python 腳本。（§8.8 的互通測試是不同語言的 process 共用一塊記憶體。）
- R3 **Baseline 不可被實驗改壞**：實驗功能一律由執行期參數或獨立目錄隔離（§12.1）。每加一個功能，先跑該功能的測試，再跑完整 regression。
- R4 **不虛構結果**：沒執行過的測試不得寫 PASS。環境不足寫 `SKIPPED` 加原因；`SKIPPED` 不等於 `PASS`。
- R5 **規格有錯或做不到時**：停下來，把原因與最小修改方案寫進 `docs/deviations.md`，再照修改方案做。不得默默換演算法。
- R6 **相依套件**：C／C++ 只用標準函式庫與 Linux API；Python 只用 stdlib，`matplotlib` 選配。Rust 的額外相依在選配啟動時另外審查，不阻擋主線。
- R7 **語言慣例**：程式輸出、log、錯誤訊息、JSON key 用英文；程式註解與文件用台灣繁體中文。
- R8 **協定檢查不可用 `assert()`**：Release build 帶 `-DNDEBUG`。所有協定 / 參數檢查用一般 `if` 回傳 Status。
- R9 **不自行使用 sudo**：缺套件時印出安裝指令，把 Phase 標為 `BLOCKED`。
- R10 **所有 syscall 都經過 L0 `sys` 模組**（§4.1）。其他模組不得直接呼叫 syscall。這是 §13.4 syscall 掃描的前提。
- R11 **外部工具的用法以當下官方文件為準**：新增工具或啟動選配前，查官方文件確認版本與參數；與本檔不符時依 R5 記錄。

### 0.4 Phase 證據格式 `reports/phase-<N>.json`

```json
{
  "phase": 3, "status": "PASS | FAIL | BLOCKED | SKIPPED",
  "git_commit": "<實際 commit>",
  "commands": [{"cmd": "<實際執行的指令>", "exit": 0, "summary": "<關鍵輸出摘要>"}],
  "tests": {"passed": 0, "failed": 0, "skipped": [{"id": "", "reason": ""}]},
  "known_limitations": [],
  "deviations": []
}
```

### 0.5 `PROGRESS.md` 格式

```
| Phase | 內容 | 狀態 | commit | 報告 |
| 0 | Environment probe | PASS | abc1234 | reports/phase-0.json |
```

---

## 1. 範圍

### 1.1 要做的東西

同一台機器上，一個 Producer process 與一個 Consumer process 透過 sealed memfd 上的有界 SPSC ring 傳遞訊息；以 shared futex 做阻塞等待；由 Controller process 管理啟動、正常排空、crash abort。C11 與 C++20 各寫一套，跑共同測試、驗證互通，再以固定條件量測。

技術主軸：跨程序同步、memory ordering 的有限模型、futex 等待、不信任對端的防禦、故障注入、資源回收，以及可解釋的 C／C++ 設計與量測。目的是學習及 Linux 系統軟體／韌體面試展示。

### 1.2 Non-Goals（禁止加入）

- 任何 storage 方向：disk persistence、WAL、durable replay、file I/O data path、io_uring、block-device 風格的 workload 或命名。
- 「request ring + completion ring」成對的雙向佇列設計。
- Network IPC、RPC framework、message broker、service discovery daemon。
- Docker、K8s、kernel module、eBPF、硬體 PMU（`perf`）量測、huge pages。
- SHM 內的動態配置器、ring resize、x86-64 以外的架構。
- Crash 後原地修復舊 session、exactly-once crash delivery。
- 用 qemu 模擬 ARM 來「驗證弱記憶體序」；主線僅依 §16 的有限模型與已執行的原生檢查說明保證。

Rust／loom 與原先的進階實驗已撤出主線；只有重新確認範圍後才另立提案，見 §17。

---

## 2. 已定案的設計決策

實作時不得改回其他做法。

| # | 決策 | 原因（解決的衝突 / bug） |
|---|---|---|
| D1 | 核心原語是 **lease + staging**：`claim → stage → flush`（送）、`peek → defer → flush_release`（收）。`commit = stage + flush`；`release = defer + flush_release`。Copy API 與 batch 都建在它上面。 | 單一發布路徑。Zero-copy、copy、batch 三者不可能語意分歧。Batch 若事後外掛會動到已凍結的核心，所以一開始就放進原語。 |
| D2 | `wait_writable / wait_readable` 進入等待前**一定先 flush** 自己尚未發布的 staged / deferred。 | 否則 Producer 握著未發布的訊息去等空位、Consumer 握著未釋放的格子去等資料，雙方互等。 |
| D3 | 通知模式 `notify_mode` 寫在 header，建立後唯讀：`POLL` / `ALWAYS` / `COND`。 | 兩端若各自決定，一端不 wake、另一端在睡就會卡死。 |
| D4 | 停止用共享狀態 `STOPPING`。Controller→Worker 的控制訊息只有 `START`。 | Queue 不滿時 Producer 不會進入等待，放在等待路徑上的 STOP 檢查永遠不會執行。每次操作本來就讀 `lifecycle_state`。 |
| D5 | Consumer 判斷 END_OF_STREAM 時**先讀 state、再讀 tail**。 | 反過來會漏掉 Producer 的最後一筆。 |
| D6 | 共享記憶體用 `memfd_create` + seals，fd 由 exec 繼承：worker 的 **fd 3 = control socket、fd 4 = memfd**。不使用 `shm_open` 與名稱。 | 沒有名稱就沒有「Controller 在 unlink 前 crash 留下殘留物」這類問題，也不需要清理工具；`F_SEAL_SHRINK` 讓對端無法用 truncate 造成 SIGBUS。繼承 fd 可省去 cmsg 協定。 |
| D7 | 對端視為**不可信**：所有從共享記憶體讀出的值只讀一次到區域變數、檢查範圍後才使用；header 的不變欄位在 attach 時複製到 endpoint 私有狀態，之後不再從共享區讀。 | 防 double-fetch 與越界。保證範圍見 §6.5。 |
| D8 | Benchmark 量測區間用共享欄位 `bench_phase` 標記。 | 不需要用控制訊息打斷 hot path。 |
| D9 | Crash 注入由 worker 在注入點 `kill(getpid(), SIGKILL)`；另有以 L0 syscall 計數觸發的 `--crash-at-syscall`。 | 不需要外部握手或 ptrace，兩套實作採相同規則。 |
| D10 | Controller 以 control socket 的 EOF 偵測 worker 死亡，再 `wait4`。 | 不需要 SIGCHLD handler。前提：fd 不外洩（§8.2）。 |
| D11 | Worker 不寫 `lifecycle_state`；協定錯誤時送 `FATAL`，由 Controller abort。 | State 只有一個 writer。 |
| D12 | 任何 worker 以 signal 或非 0 結束，session 一律 ABORTED，即使它已送出 DONE。 | 判定規則單一，syscall 掃描的預期結果才能一致。 |
| D13 | 統計用檔案輸出（每個 process 一個 JSON），由 Python 合併。 | C／C++ 不需要解析 JSON。 |
| D14 | 時鐘一律 `CLOCK_MONOTONIC`；延遲拆解用兩個 histogram（全部樣本 / 剛從 futex 醒來的樣本），不用 `rdtscp`。 | 不需要 TSC 校正；仍能分開 fast path 與 wake path。 |
| D15 | `ftruncate` 後一定 `posix_fallocate`，再加 seals。 | 延遲配置在記憶體不足時會於寫入時 SIGBUS。 |
| D16 | U15 在沒有 control fd 的核心介面使用 5000 ms 等待切片，並統計 `late_ready`；程序測試仍依 D009 監看控制事件。 | 區分長切片觀察與帶控制監看的 race／chaos 測試，不把 timeout 後就緒直接當成 lost wakeup 證明。 |
| D17 | C++ 用 `std::atomic_ref<T>` 包 mapping 內的純整數欄位。 | `std::atomic<T>` 不是 implicit-lifetime type；futex word 也維持是單純的 `uint32_t`。 |
| D18 | 64-bit position 不處理 wraparound。提供 `--initial-position` 測 32-bit 截斷。 | 溢位需數萬年；常見 bug 是 index 被截成 32-bit。 |
| D19 | 等待協定先寫 Python model checker（Phase 1），通過後才寫任何語言的等待程式碼。`COND` 與 `ALWAYS` 在各語言的等待階段一起實作。 | 先檢查協定，再實作兩套核心。 |
| D20 | Rust／loom 為選配；原 Region 泛型方案不再是主線要求（D008）。 | 編號保留作歷史識別，啟動選配前重新評估。 |
| D21 | C／C++ 的核心可在呼叫端提供的記憶體上運作（不經 fd）。 | 支援 corrupt 與 C libFuzzer 直接餵記憶體影像。 |
| D22 | 多 worker 拓樸要求已撤回（D008）。 | 主線維持一個 Producer、一個 Consumer 的 SPSC。 |
| D23 | PACKED_HOT 與 cached peer index 實驗要求已撤回（D008）。 | 保留已驗證的 baseline；不啟用未實作的 flags 或 hook。 |
| D24 | 不做：Miri、TSan 跑多程序、ptrace、`SCM_RIGHTS`、`rdtscp`、30 分鐘 soak 當 Gate、全參數矩陣 benchmark。 | 各有更簡單且等效的替代（見對應章節），或在本環境不可用。 |
| D25 | Status 名稱用 `END_OF_STREAM`。 | `EOF` 是 C stdio 巨集。 |

---

## 3. 環境與資源

### 3.1 硬性前提（Phase 0 不符即停止）

- `uname -m` = `x86_64`，little-endian，page size 4096。
- `nproc` ≥ 2（建議 ≥ 4；hiccup 偵測需要第 3 顆 CPU）。
- GCC／g++ ≥ 12、CMake ≥ 3.22、Ninja、Python ≥ 3.10。
- Clang／libFuzzer、gdb、strace、matplotlib 是按需工具；Rust／Cargo 為選配，不得阻擋 C／C++ 主線。C fuzz 沒有可用 runtime 時保留 `SKIPPED` 與原因。
- `MemAvailable` ≥ 2 GiB。
- Repo 放在 WSL 的 Linux 檔案系統，不可放 `/mnt/c`。

### 3.2 安裝指令（缺套件時印給使用者）

```bash
sudo apt-get update && sudo apt-get install -y build-essential cmake ninja-build python3
```

只列出實際缺項所需的安裝指令，不自行執行。Clang、gdb、strace 等工具另按工作需要安裝。

### 3.3 資源上限

- 編譯平行度上限 `-j4`。
- 測試預設循序執行；同時最多 2 個 session。
- 最大單一 mapping：`capacity=65536, max_payload=4096` → 272,633,856 bytes（約 260 MiB），只在 `large` suite 執行；執行前要求 `MemAvailable` ≥ 1 GiB，不足則 `SKIPPED`。
- 所有 mapping 使用 `MAP_SHARED | MAP_POPULATE`。

### 3.4 Capability probe（每語言各自實作 `probe --json`）

1. `memfd_create(MFD_CLOEXEC | MFD_ALLOW_SEALING)` 成功；加上 `F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL` 後 `ftruncate` 會失敗。
2. fork + exec 的子 process 經繼承的 fd 映射同一塊記憶體，改 32 / 64-bit atomic，父 process 讀到。
3. Atomic 為 lock-free（C：`ATOMIC_LLONG_LOCK_FREE == 2`；C++：`atomic_ref<uint64_t>::is_always_lock_free`）。
4. Shared futex：WAIT 後被另一 process WAKE；值不符回 `EAGAIN`；timeout 回 `ETIMEDOUT`。
5. `sched_setaffinity` 可用。
6. 既有 probe 另記錄 `futex_waitv` 能力；這是額外資訊，不是 SPSC 主線 Gate。

---

## 4. 架構

```
Controller（單執行緒；唯一 creator；唯一 lifecycle_state writer）
   │  socketpair(AF_UNIX, SOCK_SEQPACKET) ×2 —— 只傳 16-byte 控制 frame
   ├── Producer process（fork + exec，子命令 worker；fd 3 = control、fd 4 = memfd）
   └── Consumer process（同上）
            │
            ▼  資料只走這裡
   sealed memfd：Header(4096 B) ｜ Ring slots
```

### 4.1 每語言的模組分層（上層只能依賴下層）

| 層 | 模組 | 責任 |
|---|---|---|
| L0 | `sys` | 所有 syscall 的包裝與計數：futex、memfd、fcntl、mmap、socketpair、send / recv、poll、fork / exec、wait4、clock、nanosleep、affinity、getrandom |
| L1 | `layout` | ABI 常數、offset、compile-time assert、header 驗證 |
| L2 | `region` | 一塊已驗證的共享記憶體：可來自 memfd，也可來自呼叫端提供的記憶體（D21）|
| L2 | `session` | creator 端：建立 memfd、初始化、改 state、銷毀 |
| L2 | `endpoint` + `queue` | role 端：attach、lease / staging 原語、copy API |
| L3 | `wait` | `wait_readable / wait_writable`、通知、spin |
| L4 | `ctrl` | 控制 frame 收送 |
| L5 | `controller`、`worker` | process 編排、workload、驗證、統計、注入 |
| L6 | `cli` | 參數解析、子命令 |

L0–L3 是 library，可在單一 process 內做單元測試。

---

## 5. Shared Memory ABI v1

只支援 x86-64 little-endian。Header 固定 4096 bytes。共享區內不得有 pointer、動態容器、vtable、mutex 物件。C／C++ 的 layout 與存取寬度依下表固定；實際互通由 §8.8 與 Phase 7 驗收。

### 5.1 Header

| Offset | Size | 欄位 | Writer / 存取 |
|---|---|---|---|
| 0x000 | 8 | `magic` = ASCII `"SIPC0001"` | init 後唯讀 |
| 0x008 | 4 | `abi_version` = 1 | 唯讀 |
| 0x00C | 4 | `header_size` = 4096 | 唯讀 |
| 0x010 | 16 | `generation`（getrandom 16 bytes） | 唯讀 |
| 0x020 | 4 | `capacity`（2 的次方，2 … 65536） | 唯讀 |
| 0x024 | 4 | `max_payload`（64 … 4096） | 唯讀 |
| 0x028 | 4 | `slot_stride` | 唯讀 |
| 0x02C | 4 | `flags`（baseline 必須為 0；原實驗 bit 不啟用） | 唯讀 |
| 0x030 | 8 | `total_bytes` | 唯讀 |
| 0x038 | 4 | `notify_mode`（0 POLL、1 ALWAYS、2 COND） | 唯讀 |
| 0x03C | 4 | 保留 = 0 | 唯讀 |
| 0x040 | 8 | `initial_position` | 唯讀 |
| 0x080 | 4 | `lifecycle_state`（atomic u32） | Controller 寫（release）；其他 acquire 讀 |
| 0x084 | 4 | `abort_reason`（atomic u32） | Controller 在設 ABORTED 之前寫 |
| 0x088 | 4 | `bench_phase`（atomic u32：0 warmup、1 measure、2 cooldown） | Controller 寫；worker relaxed 讀 |
| 0x100 | 8 | `head`（atomic u64） | Consumer 寫 |
| 0x180 | 8 | `tail`（atomic u64） | Producer 寫 |
| 0x200 | 4 | `not_empty_epoch`（atomic u32，futex word） | Producer、Controller 做 fetch_add |
| 0x240 | 4 | `not_empty_waiters`（atomic u32） | Consumer 寫（僅 COND） |
| 0x280 | 4 | `not_full_epoch`（atomic u32，futex word） | Consumer、Controller 做 fetch_add |
| 0x2C0 | 4 | `not_full_waiters`（atomic u32） | Producer 寫（僅 COND） |
| 0x300 | 4 | `producer_attached`（atomic u32） | Producer CAS 0→1 |
| 0x340 | 4 | `consumer_attached`（atomic u32） | Consumer CAS 0→1 |
| 0x1000 | — | ring slots | 依 SPSC ownership |

`flags` 非 0 一律回 `ABI_MISMATCH`。原實驗使用的 header 區域仍為保留 bytes；不移動既有 offset，也不新增另一種 layout。

`lifecycle_state` 值：`INIT=0, READY=1, RUNNING=2, STOPPING=3, DRAINING=4, STOPPED=5, ABORTED=6`。

### 5.2 Slot

| Offset | Size | 欄位 |
|---|---|---|
| +0 | 8 | `sequence`（u64，等於該訊息的 position） |
| +8 | 4 | `length`（u32，1 … max_payload） |
| +12 | 4 | 保留 = 0 |
| +16 | max_payload | payload |

```
slot_stride = align_up(16 + max_payload, 64)          // 64→128、256→320、4096→4160
total_bytes = 4096 + (uint64)capacity * slot_stride
slot_addr(pos) = base + 4096 + (pos & (capacity - 1)) * slot_stride     // 全程 64-bit 運算
```

Slot 欄位不是 atomic，可見性由 head / tail 的 release / acquire 保護。

### 5.3 驗證

- Compile time：每個欄位 offset、`sizeof`、`alignof`、atomic lock-free。
- Attach（來源是 memfd 時）：`F_GET_SEALS` 必須含 `F_SEAL_SHRINK` 與 `F_SEAL_GROW`，且不含 `F_SEAL_WRITE`；`fstat().st_size ≥ 4096`。不符回 `ABI_MISMATCH`。
- 先只映射 4096 bytes 驗證 header，任何一項不符回 `ABI_MISMATCH`，且不得存取 ring：magic → abi_version → header_size → generation（與參數比對）→ capacity 是 2 的次方且在範圍 → max_payload 在範圍 → slot_stride 等於公式值 → total_bytes 等於公式值且等於來源大小 → flags 合法 → notify_mode ≤ 2。
- 以上通過後檢查 `state == READY`，不符回 `INVALID_STATE`。再以 `total_bytes` 重新映射整塊。
- 通過驗證的 `capacity`、`max_payload`、`slot_stride`、`notify_mode`、`initial_position`、`flags` 複製到 endpoint 私有狀態；之後一律使用私有副本（D7）。

---

## 6. SPSC 核心

### 6.1 Invariants

```
I1  0 <= tail - head <= capacity
I2  只有 Producer 寫 tail；只有 Consumer 寫 head
I3  Producer 寫 slot 前，必須已觀測到該 slot 被釋放（acquire 讀 head）
I4  Consumer 讀 slot 前，必須已觀測到該 slot 被發布（acquire 讀 tail）
I5  Consumer 讀完 slot 才釋放它
I6  slot.sequence == 該 slot 的 position
I7  一個 generation 對應一個全新 mapping；不原地重設
I8  state 未到 RUNNING 不得進入 data plane
I9  Controller 不讀寫 payload
I10 有 control fd 時，futex 請求切片最多 50 ms；取得 CPU 後依迴圈重檢 state 與控制事件（D009）
I11 進入等待前，自己的 staged / deferred 必為 0
```

Happens-before 兩個方向都要成立：

```
payload 寫入 → tail.store(release) → tail.load(acquire) → payload 讀取
payload 讀取 → head.store(release) → head.load(acquire) → slot 重用
```

### 6.2 Lease + staging 原語（唯一的資料路徑）

Producer 私有狀態：`tail_local`（已發布）、`staged`（已寫好未發布的筆數）、`claimed`。

Consumer 私有狀態：`head_local`（已釋放）、`deferred`（已讀完未釋放的筆數）、`peeked`。

`tail_local`、`head_local` 初值為 `initial_position`。`capacity`、`max_payload` 皆為私有副本。

```
claim() -> (status, payload_ptr)                         // Producer
  s = state.load(acquire)
  if s == ABORTED: return SESSION_ABORTED
  if s in {STOPPING, DRAINING, STOPPED}: return SHUTTING_DOWN
  if s != RUNNING: return INVALID_STATE
  if claimed: return INVALID_STATE
  pos  = tail_local + staged
  h    = head.load(acquire)                              // 只讀一次
  used = pos - h                                         // 無號減法
  if used > capacity or used < staged: return PROTOCOL_ERROR      // h 必須落在 [pos - capacity, tail_local]
  if used == capacity: return WOULD_BLOCK
  claimed = true
  return OK, slot(pos).payload
stage(len) -> status
  if !claimed: return INVALID_STATE
  if len < 1 or len > max_payload: return INVALID_ARGUMENT        // lease 維持有效
  pos = tail_local + staged
  slot(pos).sequence = pos; slot(pos).length = len; slot(pos).reserved = 0
  staged += 1; claimed = false
  return OK
flush() -> status                                        // 不檢查 state：STOPPING 後仍須能發布已 staged 的訊息
  if claimed: return INVALID_STATE
  if staged == 0: return OK
  tail.store(tail_local + staged, release)               // COND 模式用 seq_cst
  tail_local += staged; staged = 0
  notify_not_empty()                                     // §7
  return OK
commit(len) = stage(len)，成功後 flush()
cancel()    : claimed = false（不碰共享記憶體）
peek() -> (status, payload_ptr, len)                     // Consumer
  s = state.load(acquire)                                // D5：一定先讀 state
  if s == ABORTED: return SESSION_ABORTED
  if s not in {RUNNING, STOPPING, DRAINING}: return INVALID_STATE
  if peeked: return INVALID_STATE
  pos = head_local + deferred
  t   = tail.load(acquire)                               // 只讀一次
  avail = t - pos                                        // 無號減法
  if avail > capacity - deferred: return PROTOCOL_ERROR  // t 必須落在 [pos, head_local + capacity]
  if avail == 0: return (s == DRAINING) ? END_OF_STREAM : WOULD_BLOCK
  seq = slot(pos).sequence; len = slot(pos).length; rsv = slot(pos).reserved     // 各只讀一次
  if seq != pos or len < 1 or len > max_payload or rsv != 0: return PROTOCOL_ERROR
  peeked = true
  return OK, slot(pos).payload, len                      // 之後一律用這個區域變數 len
defer() -> status
  if !peeked: return INVALID_STATE
  deferred += 1; peeked = false
  return OK
flush_release() -> status
  if peeked: return INVALID_STATE
  if deferred == 0: return OK
  head.store(head_local + deferred, release)             // COND 模式用 seq_cst
  head_local += deferred; deferred = 0
  notify_not_full()
  return OK
release() = defer()，成功後 flush_release()
unpeek()  : peeked = false（訊息仍在）
```

Lease 生命週期：`claim` 回傳的指標只在 `stage / cancel` 之前有效；`peek` 回傳的指標只在 `defer / unpeek` 之前有效。C++ 使用 move-only RAII 型別，C 以旗標在執行期檢查；呼叫端仍須確保 owner 與 mapping 活得比 lease 久。

收到 `END_OF_STREAM` 或 `SHUTTING_DOWN` 後，呼叫端必須各自 `flush_release()` / `flush()` 一次再結束。

### 6.3 Copy API

```
try_send(data, len):
  if len < 1 or len > max_payload: return INVALID_ARGUMENT        // 不改變 queue
  r = claim(); if r != OK: return r
  memcpy(ptr, data, len); return commit(len)
try_recv(buf, buf_cap, &len):
  r = peek(); if r != OK: return r
  if len > buf_cap: { unpeek(); return INVALID_ARGUMENT }         // 不消耗訊息
  memcpy(buf, ptr, len); return release()
send_until(data, len, deadline_ns):
  loop: r = try_send(...); if r != WOULD_BLOCK: return r
        r = wait_writable(deadline_ns); if r != OK: return r
recv_until(...)：對稱，使用 wait_readable
```

`deadline_ns` 是 `CLOCK_MONOTONIC` 的絕對時間。Hot path 不得有 heap allocation、不得寫 log。

### 6.4 Status 碼（兩語言數值相同）

```
OK=0  WOULD_BLOCK=1  TIMEOUT=2  END_OF_STREAM=3  SHUTTING_DOWN=4
INVALID_ARGUMENT=5  INVALID_STATE=6  ABI_MISMATCH=7  SESSION_ABORTED=8
PROTOCOL_ERROR=9  SYSTEM_ERROR=10  PEER_LOST=11
```

### 6.5 不信任對端的保證範圍

共享記憶體內容可能被有 bug 或惡意的對端任意改寫。本專案保證：

- **保證**：不會因共享記憶體的內容而越界讀寫、不會把超過 `buf_cap` 的資料寫進呼叫端 buffer、不會進入與輸入無關的無窮迴圈；異常內容一律以 Status 回報。
- **不保證**：惡意對端下的 liveness（對端可以永遠不發布）；payload 內容的正確性；語言標準層面對「另一個 process 同時改寫同一位元組」的形式定義。
- **規則**：
  1. 共享區的每個欄位在一次操作中只讀一次，讀進區域變數後才檢查與使用。
  2. 迴圈上限、index mask、複製長度只能來自 endpoint 私有副本或已檢查的區域變數。
  3. Copy API 是對不可信對端的安全介面。Lease 介面交出的 payload 指標指向可能被同時改寫的記憶體，使用者必須自行複製後再解析（寫進 API 註解）。
  4. memfd 帶 `F_SEAL_SHRINK`，對端無法縮小檔案造成 SIGBUS。

---

## 7. 等待與通知

Futex 一律用 shared 版本：`FUTEX_WAIT` / `FUTEX_WAKE`，**禁止** `FUTEX_PRIVATE_FLAG`。`FUTEX_WAIT` 的 timeout 是相對時間。

### 7.1 三種 `notify_mode`

| 模式 | 發布端（`flush` / `flush_release` 內的 notify） | 等待端 |
|---|---|---|
| `POLL` | 不做任何事 | 純 spin（`pause`），不呼叫 futex |
| `ALWAYS` | `epoch.fetch_add(1, release)` → `FUTEX_WAKE(epoch, 1)` | spin 後 futex 等待 |
| `COND` | `if waiters.load(seq_cst) != 0 { epoch.fetch_add(1); FUTEX_WAKE(epoch, 1) }` | spin 後登記 waiter，再 futex 等待 |

### 7.2 等待演算法（`wait_readable`；`wait_writable` 對稱）

`readable()` 是不改變任何狀態的判斷式：依 `peek` 的順序讀 state 與 tail，回傳「現在呼叫 peek 不會得到 WOULD_BLOCK」（含 EOS、ABORTED、錯誤，交給下一次 peek 回報）。COND 模式下其中對 tail 的讀取用 seq_cst。

```
wait_readable(deadline_ns):
  flush_release()                                 // D2 / I11；wait_writable 則是 flush()
  spins = 0; limit = spin_limit()                 // §7.6
  loop:
    if readable(): spin_feedback(true, spins); return OK
    now = clock(); if now >= deadline_ns: return TIMEOUT       // spin 階段每 1024 次才取一次時鐘
    if 距離上次檢查 control fd >= 50 ms:
        if control fd 出現 EOF/HUP: return PEER_LOST
    if notify_mode == POLL or spins < limit:
        cpu_pause(); spins += 1; continue
    spin_feedback(false, spins)
    if notify_mode == COND: waiters.store(1, seq_cst)
    e = epoch.load(acquire)                       // 一定在下面的重新檢查「之前」讀
    if readable():
        if COND: waiters.store(0, release)
        return OK
    hook(PRE_WAIT)                                // 測試用（§13.3）；位置必須在重新檢查之後、futex_wait 之前
    slice = min(deadline_ns - now, wait_slice_ms)
    rc = futex_wait(epoch, e, slice)              // 0 / EAGAIN / EINTR / ETIMEDOUT 都回到 loop
    if COND: waiters.store(0, release)
    if rc 是其他 errno: return SYSTEM_ERROR
    if rc == ETIMEDOUT and readable(): stats.late_ready += 1
    woke_from_futex = true                        // 供 §9.6 的第二個 histogram 使用
    spins = 0
```

`wait_slice_ms` 預設 50，可用 `--wait-slice-ms` 調整。帶 control fd 時，實際 futex 請求另以 50 ms 封頂，並受原絕對 deadline 限制；這不是 OS／虛擬機重新排程的 wall-clock 保證。U15 不帶 control fd，才使用完整 5000 ms 切片（D009）。

### 7.3 `ALWAYS` 的正確性論證

發布端：`tail.store(release)` → `epoch.fetch_add(release)` → wake。等待端：`epoch.load(acquire)` → 讀 tail → `futex_wait(epoch, e)`。

- 等待端讀到新的 epoch：依 release / acquire，之前的 tail store 也可見，重新檢查會看到資料。
- 等待端讀到舊的 epoch：kernel 比對時若 epoch 已變就回 `EAGAIN`；若還沒變就入睡，隨後的 `FUTEX_WAKE` 會叫醒它。

### 7.4 `COND` 的協定與論證

四個存取必須是 `seq_cst`：發布端的 `tail.store` 與 `waiters.load`；等待端的 `waiters.store(1)` 與之後對 tail 的讀取。

在 seq_cst 全序中，下列兩種情況必有其一：

- 發布端的 `waiters.load` 排在等待端的 `waiters.store(1)` 之後 → 讀到 1 → bump epoch 並 wake。等待端的 epoch 是在 `waiters.store(1)` 之後、bump 之前讀的，所以 `futex_wait` 不是回 `EAGAIN` 就是被 wake。
- 發布端的 `waiters.load` 排在 `waiters.store(1)` 之前 → `tail.store` 更早 → 等待端在 `waiters.store(1)` 之後的重新檢查一定看得到新的 tail，不會入睡。

head / `not_full` 方向完全對稱。Controller 改 state 時永遠無條件 bump 兩個 epoch 並 `FUTEX_WAKE(INT_MAX)`，不看 waiters。

### 7.5 errno 處理

| 情況 | 行為 |
|---|---|
| `EAGAIN` | epoch 已變，回 loop 重檢（`stats.futex_eagain += 1`） |
| `EINTR` | 回 loop；總 deadline 不延長 |
| `ETIMEDOUT` | 只代表切片到期；回 loop |
| Spurious wakeup | 一律重新判斷 predicate |
| 其他 errno | 回 `SYSTEM_ERROR`，worker 送 `FATAL` |

### 7.6 Spin 策略（endpoint 私有，不影響正確性）

`--spin N`：固定上限 N（預設 0）。`--spin auto`：自適應，兩語言演算法相同：

```
狀態：L = 256（上限）；w = 0（等待次數）
常數：L_MIN = 16；L_MAX = 16384
spin_limit():
  w += 1
  return (w % 32 == 0) ? L_MAX : L            // 每 32 次等待做一次長探測
spin_feedback(satisfied, k):                  // k = 這次實際 spin 的次數
  if satisfied: L = clamp((3 * L + (2 * k + 16)) / 4, L_MIN, L_MAX)
  else:         L = max(L_MIN, L / 2)
```

統計檔輸出 `spin_limit_final`。

---

## 8. Lifecycle 與 Controller

### 8.1 狀態機

```
INIT → READY → RUNNING → (STOPPING →) DRAINING → STOPPED
任一非終止狀態 → ABORTED（終止；不可回 RUNNING）
```

STOPPED 在 EOF 與 wait4 退出驗證完成前，仍可因異常退出轉成 ABORTED；

此例外用來滿足 §8.4 的退出驗證要求，見 [D002](deviations.md#d002stopped-後仍須驗證退出結果)。

Controller 每次改 state 的固定動作（封裝成一個函式）：`state.store(new, release)` → 兩個 epoch 各 `fetch_add(1, release)` → 兩個 epoch 各 `FUTEX_WAKE(INT_MAX)`。設 `ABORTED` 前先寫 `abort_reason`。

### 8.2 啟動順序

1. Controller 忽略 `SIGPIPE`；對 `SIGINT / SIGTERM` 裝 handler（只設旗標）。記錄 `fds_at_start`。
2. `memfd_create("ipc_lab", MFD_CLOEXEC | MFD_ALLOW_SEALING)` → `ftruncate` → `posix_fallocate` → `fcntl(F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL)` → `mmap`。
3. 產生 16-byte generation（`getrandom`）；初始化 header（head = tail = `initial_position`；兩個 epoch = `--initial-epoch`，預設 0）；最後 `state.store(READY, release)`。
4. 對每個 worker：`socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC)`。fork 之前，把「子端 socket」與「memfd」各用 `fcntl(F_DUPFD_CLOEXEC, 10)` 複製到 ≥ 10 的號碼。fork 後子 process 執行 `dup2(sock_dup, 3)`、`dup2(memfd_dup, 4)`，再 `execv(<worker exe>, argv)`。父 process 立刻關閉子端 socket 與兩個暫時的 dup。
   - **為何要先搬到 ≥ 10**：若原本的 fd 剛好是 3 或 4，直接 `dup2` 會互相覆蓋，或因「來源等於目的」而不清除 `CLOEXEC`。
   - 其他所有 fd（含另一個 worker 的 socket）都必須是 `CLOEXEC`，否則 worker 死掉時 Controller 收不到 EOF（D10 失效）。
   - `<worker exe>` 預設 `/proc/self/exe`；`--producer-exe / --consumer-exe` 可指定其他語言的執行檔（§8.8）。
5. 把 `{controller_pid, producer_pid, consumer_pid}` 寫入 `<out-dir>/live.json`（寫暫存檔再 `rename`）。
6. Worker 啟動：`prctl(PR_SET_PDEATHSIG, SIGKILL)` → 檢查 `getppid() == --parent-pid`（不符直接 exit 4）→ 忽略 `SIGPIPE`、裝空的 `SIGUSR1` handler → 設 CPU affinity → 由 fd 4 attach（§5.3）→ 關閉 fd 4 → 對自己的 `*_attached` 做 CAS 0→1（失敗回 `INVALID_STATE`）→ 送 `ATTACHED`。
7. Controller 收齊兩個 `ATTACHED`（期限 5 s）→ 設 `RUNNING` → 對兩邊送 `START`。
8. Worker 收到完整合法的 `START`（最多等 10 s，逾時 exit 4）後驗證 state。

   Producer 接受 RUNNING / STOPPING；Consumer 接受 RUNNING / STOPPING / DRAINING，

   以容許 Controller 在 worker 被排程前已向前推進。ABORTED 對應 exit 2，

   其餘狀態拒絕。原因見 [D004](deviations.md#d004收到-start-時狀態可能已向前推進)。

Controller 必須維持單執行緒（`PR_SET_PDEATHSIG` 綁定建立子 process 的那條執行緒）。

### 8.3 控制 frame

固定 16 bytes：`u32 type, u32 code, u64 arg`（little-endian）。一律 `send(..., MSG_NOSIGNAL)`。

| type | 名稱 | 方向 | 意義 |
|---|---|---|---|
| 1 | `ATTACHED` | Worker→Controller | attach 與驗證成功 |
| 2 | `START` | Controller→Worker | 可進入 data plane |
| 3 | `PRODUCER_DONE` | Producer→Controller | 之後不會再發布；`arg` = 已送筆數 |
| 4 | `CONSUMER_DONE` | Consumer→Controller | 已收到 END_OF_STREAM；`arg` = 已收筆數 |
| 5 | `FATAL` | Worker→Controller | `code` = Status；Controller 必須 abort |

### 8.4 正常結束

1. `--messages N`：Producer 送完 N 筆。`--duration-s`：Controller 計時到後設 `STOPPING`，Producer 下一次 `claim` 得到 `SHUTTING_DOWN`。
2. Producer `flush()` → 寫統計檔 → 送 `PRODUCER_DONE` → exit 0。
3. Controller 收到 `PRODUCER_DONE` 才設 `DRAINING`。
4. Consumer 收到 `END_OF_STREAM` → `flush_release()` → 寫統計檔 → 送 `CONSUMER_DONE` → exit 0。
5. Controller 設 `STOPPED`，等兩個 worker 的 socket EOF 並 `wait4`（取得 rusage），期限 5 s；逾時走 abort（`EXIT_TIMEOUT`）。任一 worker 的結束狀態不是 exit 0 → 走 abort（D12）。
6. 寫 `controller.json`、`munmap`、關閉 fd、記錄 `fds_at_end`、exit 0。

### 8.5 Abort

觸發條件與 `abort_reason`：

```
1 WORKER_EXIT      worker 在送出 DONE 之前 socket EOF，或任何時候以非 0 / signal 結束
2 WORKER_FATAL     收到 FATAL frame
3 STARTUP_TIMEOUT  5 s 內未收齊 ATTACHED
4 WATCHDOG         超過 --watchdog-s（預設 0 = 停用；harness 另有外層 timeout）
5 SIGNAL           Controller 收到 SIGINT / SIGTERM
6 EXIT_TIMEOUT     STOPPED 後 worker 未在 5 s 內結束
7 INTERNAL         Controller 自己的 syscall 失敗
```

流程（可重複呼叫；每個資源只釋放一次）：寫 `abort_reason` → 設 `ABORTED`（含 bump + wake）→ 等倖存 worker 自行結束，期限 2 s → 仍存活者 `SIGKILL` → `wait4` 全部回收 → 寫 `controller.json`（`result = "ABORTED"`）→ 釋放資源 → exit 2。

Worker 看到 `SESSION_ABORTED` 或 `PEER_LOST`：盡力寫統計檔（`status` 註明），exit 2。

### 8.6 Crash 行為表

| Crash 位置 | 結果 |
|---|---|
| Producer 在 flush 之前 | 未發布的 slot 無效；session ABORTED |
| Producer 在 tail 發布後、wake 前 | Controller 的 abort wake 叫醒 Consumer；session ABORTED |
| Consumer 在釋放之前 / 之後 | session ABORTED；卡在 full 的 Producer 被 abort wake 叫醒 |
| Controller 在任何時間點 | Worker 被 PDEATHSIG 殺掉；memfd 隨最後一個 fd / mapping 消失自動回收，無任何殘留 |

Abort 之後不保證任何訊息的交付。新的 session 一律是全新的 memfd、generation、mapping。

### 8.7 `--sessions K`

Controller 依序執行 K 個獨立 session；某個 abort 後繼續下一個。所有注入類參數（`--crash-at`、`--crash-at-syscall`、`--hook`、`--chaos`）只套用在 session 0。最終 exit code：全部 OK 為 0，否則為 2。

### 8.8 Worker argv 契約與跨語言互通

Controller 把 `run` 收到的**全部**參數原樣轉給 worker，另加：

```
worker --role producer|consumer --generation <32 hex> --parent-pid <pid> --session-index <k> <run 的全部參數…>
```

每個語言的 worker 必須接受完整的 `run` 參數集（與自己無關的忽略）；`--session-index > 0` 時忽略注入類參數。統計檔路徑由 `--out-dir` 與 session index 推得（§9.7）。

argv、fd 編號、控制 frame、ABI 與統計 schema 固定後，C 或 C++ Controller 可啟動另一語言 worker。互通只在本平台驗證（Phase 7、§13.5 T040）。

---

## 9. Worker 的 workload、驗證、統計

### 9.1 Payload 格式

```
[0..8)   seq（u64 LE，等於 position）
[8..16)  timestamp_ns（u64 LE；非 --latency 時為 0）
[16..len) pattern
```

所有運算為 64-bit 無號、溢位取模。

```
mix(x):  z = x + 0x9E3779B97F4A7C15
         z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9
         z = (z ^ (z >> 27)) * 0x94D049BB133111EB
         return z ^ (z >> 31)
base     = mix(seed ^ mix(seq))
len      = max_payload                                                （預設）
len      = 16 + mix(base ^ 0x5851F42D4C957F2D) % (max_payload - 15)   （--varlen）
pattern  : 第 k 個 8-byte 字（k 從 0 起）= mix(base + k)，以 LE 寫入，最後一個字截斷到 len
```

Golden vectors（`timestamp = 0`；`fnv` 為整個 payload 的 FNV-1a 64，offset basis `0xcbf29ce484222325`、prime `0x100000001b3`）：

| seed | seq | max_payload | varlen | len | fnv |
|---|---|---|---|---|---|
| 1 | 0 | 64 | 否 | 64 | `183dda66b882c1ec` |
| 1 | 1 | 256 | 是 | 147 | `d1955f24e0c6e02b` |
| 42 | 4294967295 | 4096 | 是 | 231 | `c7045a8bfc0dbc63` |
| 3735928559 | 123456789 | 4096 | 否 | 4096 | `9610133b26af54fa` |
| 7 | 65536 | 64 | 是 | 24 | `370af37d4d8e73bb` |

每個 engine 提供 `selftest pattern --seed S --seq N --max-payload P [--varlen]`，輸出一行 `len=<n> fnv=<16 hex>`。`scripts/ipc_pattern.py` 是 Python 參考實作，必須先通過上表。

### 9.2 Profile

| `--profile` | Producer | Consumer 驗證 |
|---|---|---|
| `correctness`（預設） | 每筆產生完整 pattern | seq、len、全部 bytes |
| `perf` | 啟動時預先產生一份固定 buffer，每筆只改 seq（與 timestamp） | 只驗 seq 與 len |

### 9.3 `--api` 與 `--batch`

| 參數 | Producer | Consumer |
|---|---|---|
| `--api copy`（預設） | 在私有 buffer 產生 payload，再複製進 slot | 複製到私有 buffer 再驗證 |
| `--api lease` | 直接在 `claim` 取得的 slot 內產生 payload | 複製到私有 buffer 再驗證（§6.5 規則 3）；`perf` profile 只讀 seq |
| `--batch N`（預設 1） | 每 `stage` 滿 N 筆 `flush` 一次；遇到 `WOULD_BLOCK` 時走 `wait_writable`（會自動 flush） | 每 `defer` 滿 N 筆 `flush_release` 一次；遇到 `WOULD_BLOCK` 時走 `wait_readable` |

`batch = 1` 且 `api = copy` 時直接用 `send_until / recv_until`。

啟用 `--latency` 時例外：worker 明確展開相同的 lease / staging 原語，

以便在 stage 前與 peek 後、複製前取時鐘；copy 的資料複製語意不變。

原因與邊界見 [D001](deviations.md#d001latency-模式需要在複製前後取樣)。

### 9.4 Consumer 驗證計數

`gaps`、`dups`、`corrupt`、`len_errors`。任何一項非 0：送 `FATAL(PROTOCOL_ERROR)`，exit 3。

### 9.5 流量控制與量測區間

- `--rate R`：Producer 以 `clock_nanosleep(TIMER_ABSTIME)` 依固定時程送出；落後時不補睡，計入 `rate_lag`。
- `--burst B --burst-gap-us G`：連續送 B 筆後睡 G 微秒。
- `--producer-delay-us D --producer-delay-every K`、`--consumer-delay-us D --consumer-delay-every K`。
- `--op-timeout-ms T`（預設 10000）：每次等待的期限。逾時計入 `op_timeouts`，第一次逾時的實際耗時記為 `first_timeout_elapsed_ms`，然後重試。
- `bench_phase`：Consumer 每收到一筆就 relaxed 讀一次；值改變時取一次時鐘並記錄。只有 phase = 1 期間收到的訊息計入 `measure`。`--messages` 模式下 Controller 在 START 前把 phase 設為 1。`--duration-s D --warmup-s W`：START 後 W 秒設 1，再 D 秒設 2，接著設 `STOPPING`。

### 9.6 Latency（`--latency`）

- Producer 在 `stage` 前一刻取時鐘寫入 `[8..16)`；Consumer 在 `peek` 成功後、複製前取時鐘。差值為負時記 0 並計入 `ts_negative`。只記錄 phase = 1 的樣本。Latency run 與 throughput run 分開跑。
- 兩個 histogram：`latency_hist`（全部樣本）；`latency_hist_after_wait`（該次 `peek` 之前剛從 `futex_wait` 返回的樣本）。
- 每個 histogram 固定 496 個 bucket，預先配置：

```
idx(v):  v < 8 → v
         否則 e = floor(log2(v))；idx = (e - 3) * 8 + 8 + ((v >> (e - 3)) & 7)
low(i):  i < 8 → i
         否則 e = (i - 8) / 8 + 3；low = (8 + (i - 8) % 8) << (e - 3)
檢查值：idx(8)=8, idx(15)=15, idx(16)=16, idx(1000)=63, low(63)=960, idx(2^64-1)=495
```

### 9.7 統計檔 schema

`<out-dir>/producer.s<k>.json`、`consumer.s<k>.json`：

```json
{
  "engine": "c", "role": "consumer", "status": "OK",
  "count": 0, "bytes": 0, "first_seq": 0, "last_seq": 0,
  "would_block": 0, "spins": 0, "spin_limit_final": 0, "flushes": 0,
  "futex_waits": 0, "futex_wakes": 0, "futex_eagain": 0,
  "slice_timeouts": 0, "late_ready": 0, "sys_calls": 0,
  "op_timeouts": 0, "first_timeout_elapsed_ms": 0, "rate_lag": 0,
  "verify": {"gaps": 0, "dups": 0, "corrupt": 0, "len_errors": 0},
  "measure": {"count": 0, "bytes": 0, "t_start_ns": 0, "t_end_ns": 0},
  "latency_hist": [[63, 12]], "latency_hist_after_wait": [], "ts_negative": 0
}
```

`<out-dir>/controller.json`（`fds_at_start / fds_at_end` 是 Controller 在第一個 session 之前與最後一個 session 清理之後 `/proc/self/fd` 的項目數）：

```json
{
  "engine": "c", "argv": [], "fds_at_start": 0, "fds_at_end": 0, "sys_calls": 0,
  "sessions": [{
    "index": 0, "result": "OK", "abort_reason": 0,
    "capacity": 1024, "max_payload": 256, "slot_stride": 320, "shm_bytes": 331776,
    "notify": "always", "initial_position": 0,
    "head_final": 0, "tail_final": 0, "wall_ms": 0,
    "producer": {"pid": 0, "exe": "", "exit_kind": "exit", "exit_code": 0, "signal": 0,
                 "utime_us": 0, "stime_us": 0, "nvcsw": 0, "nivcsw": 0, "maxrss_kb": 0},
    "consumer": {}
  }]
}
```

---

## 10. CLI

主線執行檔為 `ipc-c` 與 `ipc-cpp`。Rust CLI 僅在 Phase 9 後重新選定選配範圍時評估，不屬於目前 Gate。參數錯誤印英文訊息，exit 1。

```
ipc-X probe --json
ipc-X selftest pattern --seed S --seq N --max-payload P [--varlen]
ipc-X selftest corrupt --seed S --iters N                    # §13.2 U13
ipc-X run --out-dir DIR
      [--capacity 1024] [--max-payload 256]
      [--notify poll|always|cond] [--spin N|auto] [--wait-slice-ms 50]
      [--api copy|lease] [--batch 1]
      (--messages N | --duration-s F [--warmup-s F])
      [--profile correctness|perf] [--varlen] [--seed 1] [--latency]
      [--rate R] [--burst B --burst-gap-us G]
      [--producer-delay-us D --producer-delay-every K]
      [--consumer-delay-us D --consumer-delay-every K]
      [--op-timeout-ms 10000] [--watchdog-s 0]
      [--cpu-producer N] [--cpu-consumer N]
      [--producer-exe PATH] [--consumer-exe PATH]
      [--sessions 1] [--initial-position P] [--initial-epoch E]
      [--crash-at ROLE:POINT:N] [--crash-at-syscall ROLE:N] [--chaos SEED]
      [--hook NAME=VALUE]...
ipc-X worker ...        # 只給 Controller 用（§8.8）；fd 3 不是 socket 或 fd 4 不是 memfd 時報錯結束
```

Exit code：

```
run    : 0 全部 session OK    1 參數 / 使用錯誤    2 有 session aborted    4 Controller 系統錯誤
worker : 0 正常結束           2 看到 ABORTED / PEER_LOST    3 資料驗證失敗    4 系統錯誤
```

`run` 結束時在 stdout 印一行：`RESULT status=<OK|ABORTED> sessions=<k> out=<dir>`。

---

## 11. 語言別實作規則

### 11.1 C11

- `-std=c11 -D_GNU_SOURCE`；`<stdatomic.h>`；欄位為 `_Atomic uint32_t / uint64_t`。
- Endpoint 內快取指向 head / tail / epoch / waiters 的指標。
- 錯誤路徑用單一 `cleanup:` 標籤；每個 fd / mapping 的擁有者唯一。
- CPU pause 用 `__builtin_ia32_pause()`。

API 外型（C++ 語意比照）：

```c
int  ipc_session_create(const ipc_config *cfg, ipc_session **out);   /* 完成後 state = READY */
int  ipc_session_memfd(const ipc_session *s);                        /* 不轉移所有權 */
void ipc_session_set_state(ipc_session *s, uint32_t state);          /* 含 bump + wake */
int  ipc_session_abort(ipc_session *s, uint32_t reason);
void ipc_session_destroy(ipc_session *s);
int  ipc_endpoint_open_fd(int memfd, const uint8_t gen[16], ipc_role role,
                          const ipc_wait_opts *opts, ipc_endpoint **out);
int  ipc_endpoint_open_mem(void *base, size_t size, const uint8_t gen[16], ipc_role role,
                           const ipc_wait_opts *opts, ipc_endpoint **out);   /* D21；不檢查 seals */
void ipc_endpoint_close(ipc_endpoint *ep);
int  ipc_send_claim(ipc_endpoint *ep, uint8_t **payload);
int  ipc_send_stage(ipc_endpoint *ep, uint32_t len);
int  ipc_send_flush(ipc_endpoint *ep);
int  ipc_send_commit(ipc_endpoint *ep, uint32_t len);
void ipc_send_cancel(ipc_endpoint *ep);
int  ipc_recv_peek(ipc_endpoint *ep, const uint8_t **payload, uint32_t *len);
int  ipc_recv_defer(ipc_endpoint *ep);
int  ipc_recv_flush(ipc_endpoint *ep);
int  ipc_recv_release(ipc_endpoint *ep);
void ipc_recv_unpeek(ipc_endpoint *ep);
int  ipc_try_send(ipc_endpoint *ep, const void *data, uint32_t len);
int  ipc_try_recv(ipc_endpoint *ep, void *buf, uint32_t cap, uint32_t *len);
int  ipc_send_until(ipc_endpoint *ep, const void *data, uint32_t len, uint64_t deadline_ns);
int  ipc_recv_until(ipc_endpoint *ep, void *buf, uint32_t cap, uint32_t *len, uint64_t deadline_ns);
int  ipc_wait_writable(ipc_endpoint *ep, uint64_t deadline_ns);
int  ipc_wait_readable(ipc_endpoint *ep, uint64_t deadline_ns);
```

### 11.2 C++20

- 完全獨立重寫，不得 include 或 link C 版。
- Mapping 內欄位宣告為純 `std::uint32_t / std::uint64_t` 的 standard-layout struct；共享同步欄位的所有存取經 `std::atomic_ref<T>`。Attach 時一次讀取並快取的不可變 header 欄位，以及 §5.2 明定的非 atomic slot metadata，不在此範圍；slot 可見性仍由 head／tail 的 release／acquire 保護。`static_assert` 檢查 offset、`is_always_lock_free`、`required_alignment`，原因見 [D006](deviations.md#d006atomic_ref-的適用欄位)。
- RAII、move-only：`UniqueFd`、`Mapping`、`Region`、`Session`、`Producer`、`Consumer`、`SendLease`（解構 = cancel）、`RecvLease`（解構 = defer，不自動 flush）。
- `enum class Status`，回傳值標 `[[nodiscard]]`；hot path 函式 `noexcept`，不丟例外。
- `Region` 同樣支援 fd 與呼叫端記憶體兩種來源。
- CPU pause 用 `__builtin_ia32_pause()`。

### 11.3 Rust（選配，非目前主線）

Rust 核心與 loom 已撤出目前計畫。Phase 9 完成後，只有使用者重新選定 Rust 時，才重新評估 ABI、unsafe 邊界、測試與相依；舊 v3 細節不作為自動待辦。

### 11.4 Build

| Preset | 用途 | Flags |
|---|---|---|
| `release` | 測試與 benchmark | C / C++：`-O3 -DNDEBUG -g` |
| `asan` | scenario、crash、corrupt | C / C++：`-O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer` |
| `tsan` | 僅單元測試中的雙執行緒 queue 測試 | C / C++：`-O1 -g -fsanitize=thread` |
| `fuzz` | 僅 C 的 libFuzzer target（Clang） | `-O1 -g -fsanitize=fuzzer,address,undefined` |

- 一律 `-Wall -Wextra -Wshadow -Wconversion -Werror`。
- 不用 `-march=native`、不開 LTO；benchmark 報告記錄實際 flags。
- 主線產物路徑：`build/c/<preset>/ipc-c`、`build/cpp/<preset>/ipc-cpp`。

---

## 12. 功能相容性與已知陷阱

### 12.1 目前功能組合

| 功能 | 範圍 | 相容條件 |
|---|---|---|
| notify=poll / always / cond | session 建立時固定 | Producer 與 Consumer 必須一致 |
| spin N / auto | endpoint 私有 | 不改共享狀態；poll 不使用 spin |
| api lease、batch N | worker 私有、共用核心原語 | 進入等待前 flush（D2） |
| latency | worker 私有統計 | 與 throughput 分開呈現 |
| crash-at、crash-at-syscall、chaos、hook | 測試參數，預設關閉 | 僅用於 scenario；benchmark 不帶注入參數 |
| producer-exe / consumer-exe | Controller 啟動程序 | Phase 7 驗收 C／C++ 互通 |

主線不包含非標準 ABI、額外 hook 實驗或多 worker 拓樸。

### 12.2 陷阱清單（實作時逐條檢查）

1. END_OF_STREAM 判斷必須先讀 state 再讀 tail。
2. `epoch.load` 必須在重新檢查 predicate 之前；`hook(PRE_WAIT)` 在重新檢查之後。
3. 進入等待前先 flush 自己的 staged / deferred；結束前也要 flush。
4. `flush()` 不檢查 state（STOPPING 後仍要能發布已 staged 的訊息）。
5. 等待切片到期不等於 deadline 到期；`EINTR` 不得延長 deadline。
6. fork 前先把要傳給子 process 的 fd 搬到 ≥ 10，再 `dup2` 到 3 / 4。
7. 父 process fork 後立刻關掉子端 socket；另一個 worker 的 socket 不得被繼承。
8. `ftruncate` → `posix_fallocate` → 加 seals，順序不可換；seals 加上後不可再 `ftruncate`。
9. Index 與 offset 全程 64-bit；`capacity * slot_stride` 先轉 64-bit 再乘。
10. 共享區的欄位在一次操作中只讀一次；複製長度只能用已檢查的區域變數。
11. 有 control fd 時，futex 請求切片最多 50 ms；執行緒取得 CPU 後依迴圈重檢 state 與控制事件。這不是 OS／虛擬機 wall-clock 排程保證（D009）。
12. `DRAINING` 只能在收到 `PRODUCER_DONE` 之後設定；worker 異常一律走 ABORTED。
13. Abort / cleanup 可重複呼叫；`munmap` 與 `close` 各只做一次。
14. `FUTEX_PRIVATE_FLAG` 不得出現（Gate 以 `grep -ri "FUTEX_PRIVATE\|_PRIVATE_FLAG"` 驗證為空）。
15. 會跨 exec 的 fd 要明確設定 CLOEXEC 與繼承規則，避免非目標 worker 保留 socket。
16. Controller 寫 `controller.json` 前必須已 `wait4` 回收所有 worker。
17. 所有阻塞 syscall（`recv`、`poll`、`wait4`、`clock_nanosleep`）都要處理 `EINTR`：重試，且不重設期限。
18. L0 的 syscall 計數不含時鐘讀取；計數與比較放在每個包裝函式的最前面。
19. Benchmark 與測試的 worker 用同一份程式碼路徑，只差 `--profile`。

---

## 13. 測試

### 13.1 測試分層

| 層 | 位置 | 內容 |
|---|---|---|
| Model | `model/`（Python） | 等待與 EOS 協定的 interleaving 窮舉（§16） |
| Unit | C／C++ 原生（CTest） | L0–L3，單一 process 內 |
| Fuzz | `c/fuzz/`（libFuzzer） | attach 與接收路徑面對任意記憶體影像 |
| Scenario | `scripts/test_all.py` + `tests/scenarios.json` | 執行 `ipc-X run`，檢查 exit code 與 JSON |

### 13.2 Unit 測試（每語言都要有）

- U1 layout：offset、stride（64 / 256 / 4096 → 128 / 320 / 4160）、total_bytes。
- U2 attach 負面測試：逐一竄改 magic、abi_version、header_size、generation、capacity（非 2 次方、0、超範圍）、max_payload、slot_stride、total_bytes、flags、notify_mode → `ABI_MISMATCH`；state 不是 READY → `INVALID_STATE`；未加 seals 的 memfd → `ABI_MISMATCH`。
- U3 同一 role 第二次 attach → `INVALID_STATE`。
- U4 Full / Empty：capacity = 4，送 4 筆成功、第 5 筆 `WOULD_BLOCK`；收 4 筆、第 5 次 `WOULD_BLOCK`。
- U5 Wraparound：capacity = 4 交錯送收 10,000 筆；另以 `initial_position = 2^32 - 5` 重跑。
- U6 參數：len = 0、len = max + 1 → `INVALID_ARGUMENT` 且 queue 不變；接收 buffer 太小 → `INVALID_ARGUMENT` 且訊息仍在。
- U7 Lease 狀態：重複 claim、未 claim 就 stage、claim 中 flush、重複 peek、未 peek 就 defer、peek 中 flush_release → `INVALID_STATE`；cancel / unpeek 後可重新取得同一格。
- U8 State 矩陣：依 §6.2 檢查各 state 下 claim / peek 的回傳值；`STOPPING` 下 `flush()` 仍成功；`DRAINING` 時先收完剩餘訊息才得到 `END_OF_STREAM`。
- U9 Staging：capacity = 4，`stage` 3 筆未 flush 時對端 peek 得 `WOULD_BLOCK`；flush 後依序收到 3 筆。`stage` 4 筆後 claim 得 `WOULD_BLOCK`。Consumer `defer` 2 筆未 flush 時 Producer 看不到空位；flush_release 後可再送。
- U10 竄改：slot 的 sequence / length / reserved 改壞 → peek 回 `PROTOCOL_ERROR`；tail 改成超過 `head_local + capacity` 或小於 `head_local + deferred` → peek 回 `PROTOCOL_ERROR`；head 改成大於 `tail_local` 或小於 `tail_local + staged - capacity` → claim 回 `PROTOCOL_ERROR`。
- U11 Timeout：空 queue 上 `recv_until(now + 200 ms)` 回 `TIMEOUT`，實際耗時在 [200, 400] ms。
- U12 自動 flush：capacity = 2，Producer `stage` 2 筆後呼叫 `wait_writable(now + 300 ms)`；另一執行緒的 Consumer 此時必須能收到這 2 筆。
- U13 Corrupt（`selftest corrupt --seed S --iters N`）：在呼叫端提供的記憶體上建立有效影像（capacity 8、payload 64、已發布 5 筆）。每輪從原始影像還原，然後交替兩種模式：(a) 先以 seed 決定的位置與值竄改 1–8 個 byte，再 attach；(b) 先 attach 並設為 RUNNING，再竄改，然後對 Consumer 呼叫 32 次 `try_recv`、對 Producer 呼叫 32 次 `try_send`。要求：不 crash、不越界（C / C++ 在 `asan` 下跑）、每次回傳合法 Status、回傳的 len ≤ buffer 大小、整輪在有限步數內結束。Gate 用 `--iters 200000`。
- U14 雙執行緒（同一 mapping、一送一收、1,000,000 筆）：`poll`、`always`、`cond` 各一次，另以 `batch = 8` 一次。C / C++ 另在 `tsan` preset 下執行且無報告。
- U15 Fork（父子各持一端，capacity 2，200,000 筆，`wait_slice_ms = 5000`）：`always` 與 `cond` 各一次，要求 `late_ready == 0`。
- U16 Pattern golden vectors 與 histogram 檢查值。
- U17 自適應 spin：以固定的 `(satisfied, k)` 序列餵 `spin_feedback`，C 與 C++ 得到相同的 `L` 序列（測試向量由 `scripts/ipc_pattern.py --spin-vectors` 產生）。

### 13.3 注入機制

`--hook NAME=VALUE`：

| Hook | 作用 |
|---|---|
| `consumer_pre_wait_sleep_ms` / `producer_pre_wait_sleep_ms` | 在 `hook(PRE_WAIT)` 處睡指定毫秒（只在第一次等待） |
| `producer_start_delay_ms` / `consumer_start_delay_ms` | 收到 START 後延遲進入 data plane |

`--crash-at ROLE:POINT:N`：該 role 的訊息計數達到 N（1 起算）且到達 POINT 時 `kill(getpid(), SIGKILL)`。`BEFORE_WAIT` 的 N 是第 N 次即將呼叫 `futex_wait`。Controller 的 N 是到達該點後再等的毫秒數。

Batch 發布與釋放點以該批最後一筆計數，首次達到或超過 N 即觸發；

逐筆 slot 點維持逐筆計數，見 [D003](deviations.md#d003batch-的-crash-計數在發布邊界判斷)。

```
producer:   BEFORE_SLOT_WRITE  BEFORE_TAIL_PUBLISH  AFTER_TAIL_PUBLISH  AFTER_WAKE  BEFORE_WAIT
consumer:   BEFORE_SLOT_READ   BEFORE_HEAD_RELEASE  AFTER_HEAD_RELEASE  AFTER_WAKE  BEFORE_WAIT
controller: AFTER_CREATE  AFTER_SPAWN  AFTER_ATTACHED  RUNNING  DRAINING
```

`--crash-at-syscall ROLE:N`（ROLE 含 `controller`）：該 process 的 L0 syscall 計數到達 N 時，在發出該 syscall 之前自殺。

`--chaos SEED`：每個 worker 維護 `x = mix(SEED ^ role_id)`（producer = 1、consumer = 2）。每經過上表任一 producer / consumer 注入點與 `PRE_WAIT`：`x = mix(x)`；若 `(x & 63) == 0` 則睡 `((x >> 8) % 2000)` 微秒。Seed 重現的是注入序列，不保證重現 OS 排程。

### 13.4 Syscall 掃描（`scripts/sweep_syscalls.py`）

1. 以小 workload（`--capacity 4 --messages 200 --notify always`）正常跑一次，從統計檔取得三個 process 的 `sys_calls` = K_p、K_c、K_k。
2. 對每個 ROLE，N 從 1 到 K + 5 逐一執行同一 workload 加 `--crash-at-syscall ROLE:N`（K > 600 時，前 300 個逐一、其餘取等距 300 點）。
3. 每次執行的判定（worker 的 syscall 次數會隨時序變動，所以兩種結局都合法）：
   - exit 0 → 必須符合「乾淨結束」（§13.5）。
   - exit 2 → `result = ABORTED`，總時間 < 5 s，`live.json` 內的 pid 全部不存在。
   - ROLE = controller 且 Controller 被 signal 殺掉 → `live.json` 內的 worker 在 2 s 內消失。
   - 其他任何結果（卡住、exit 3 / 4、有存活 process）→ FAIL，印出重跑指令。
4. `notify = cond` 再掃一輪。

### 13.5 Scenario 清單

除特別註明外：`--capacity 64 --max-payload 64 --notify always --profile correctness`。「乾淨結束」= exit 0、`result = OK`、`producer.count == consumer.count == tail_final - initial_position == head_final - initial_position`、verify 全 0、`live.json` 內的 pid 全部不存在。

| ID | 參數重點 | 預期 |
|---|---|---|
| T001 | `--messages 1`；payload 64 / 256 / 4096 各一次 | 乾淨結束 |
| T002 | `--messages` = 64、65、129 | 乾淨結束 |
| T003 | `--messages 100000 --varlen` | 乾淨結束 |
| T004 | `--messages 20000 --consumer-delay-us 100 --consumer-delay-every 1` | 乾淨結束；`producer.futex_waits > 0` |
| T005 | `--messages 2000 --producer-delay-us 500 --producer-delay-every 1` | 乾淨結束；`consumer.futex_waits > 0` |
| T006 | `--notify poll --messages 1000000` | 乾淨結束；兩端 `futex_waits == futex_wakes == 0` |
| T007 | `--api lease --messages 1000000 --varlen` | 乾淨結束 |
| T008 | `--initial-position 4294967291 --messages 100000` | 乾淨結束 |
| T009 | `--messages 10 --wait-slice-ms 5000 --hook consumer_pre_wait_sleep_ms=300 --hook producer_start_delay_ms=100` | 乾淨結束；`consumer.futex_eagain ≥ 1`；`late_ready == 0`；總時間 < 2 s |
| T010 | `--messages 10 --op-timeout-ms 1000 --hook producer_start_delay_ms=3000`；harness 在 `live.json` 出現後 500 ms 起、持續 2 s，每 10 ms 對 consumer 送 `SIGUSR1`（太早送會在 handler 安裝前殺掉 worker） | 乾淨結束；`consumer.op_timeouts ≥ 1`；`first_timeout_elapsed_ms` 在 [1000, 1300] |
| T011 | `--initial-epoch 4294967280 --messages 100000` | 乾淨結束 |
| T012 | `--duration-s 2 --warmup-s 0.5 --profile perf`，`always` 與 `poll` 各一次 | 乾淨結束；`measure.count > 0`；`t_end_ns - t_start_ns` 在 [1.9 s, 2.3 s] |
| T013 | `--messages 100000 --burst 256 --burst-gap-us 1000` | 乾淨結束 |
| T014 | `--capacity 4 --messages 50000`，`--spin 1000` 與 `--spin auto` 各一次 | 乾淨結束 |
| T015 | 同時啟動兩個 `run`（不同 seed、各 200,000 筆） | 兩個都乾淨結束 |
| T016 | `--sessions 100 --messages 1000` | exit 0；100 個 session 皆 OK；`fds_at_end == fds_at_start` |
| T017 | `--messages 1000000 --varlen`，`--batch 8`、`--batch 64` 各一次；另 `--capacity 4 --batch 8`（batch 大於 capacity）；另 `--api lease --batch 8` | 乾淨結束；`flushes < count` |
| T018 | `--batch 16 --messages 1003`（筆數不是 batch 的倍數） | 乾淨結束 |
| T020 | Producer 5 個 crash 點 ×（N = 1、N = 1000）；`--messages 100000`。`BEFORE_WAIT` 只用 N = 1，並加 `--capacity 4 --consumer-delay-us 200 --consumer-delay-every 1` | exit 2；`abort_reason = 1`；總時間 < 5 s；無存活 worker |
| T021 | Consumer 5 個 crash 點 ×（N = 1、N = 1000）；`--capacity 4`。`BEFORE_WAIT` 只用 N = 1，並加 `--producer-delay-us 200 --producer-delay-every 1` | 同 T020 |
| T022 | Controller `AFTER_CREATE`、`AFTER_SPAWN`、`AFTER_ATTACHED`、`RUNNING:200`、`DRAINING` | Controller 被 signal 殺掉；`live.json` 內的 worker 在 2 s 內消失 |
| T023 | `--batch 8 --crash-at producer:AFTER_TAIL_PUBLISH:1000` 與 `consumer:AFTER_HEAD_RELEASE:1000` | 同 T020 |
| T024 | `--sessions 3 --crash-at producer:AFTER_TAIL_PUBLISH:500` | exit 2；session 0 為 ABORTED；session 1、2 為 OK 且計數正確 |
| T025 | 執行中對 Controller 送 `SIGINT` | exit 2；`abort_reason = 5`；無存活 worker |
| T026 | `--watchdog-s 2 --messages 1000000000 --rate 10` | exit 2；`abort_reason = 4` |
| T030 | Stress：1,000,000 筆 ×（capacity 64 / 1024）×（payload 64 / 256 / 4096）× `--varlen` | 乾淨結束 |
| T031 | Stress：10,000,000 筆，capacity 1024，payload 64，`always` 與 `poll` | 乾淨結束 |
| T032 | Lost-wakeup 競爭：`--capacity 2 --messages 2000000 --wait-slice-ms 5000 --profile perf` | 乾淨結束；兩端 `late_ready == 0`；總時間 < 120 s |
| T033 | Large：capacity 65536，payload 4096，1,000,000 筆 | 乾淨結束，或因記憶體不足 `SKIPPED` |
| T034 | Soak：`--duration-s 300 --varlen`；harness 每 10 s 在執行截止前取樣 worker 的 fd 數與 PSS，不取已到期的第 300 秒邊界（D007） | 乾淨結束；fd 數不變；PSS 後半段不持續成長 |
| T035 | Chaos：`--chaos S`，S = 1 … 50；`--capacity 2 --messages 200000 --wait-slice-ms 5000`；S 為奇數時加 `--batch 4` | 乾淨結束；`late_ready == 0` |
| T036 | Syscall 掃描（§13.4） | 全部符合判定 |
| T040 | 互通：有序 Producer／Consumer 為 C/C、C/C++、C++/C、C++/C++；Controller 使用 Producer 的 engine。每組跑 T003、T004、T017 batch 8、T021 的 `consumer:BEFORE_HEAD_RELEASE:1000`，各用 always／cond，共 32 案 | 與原 scenario 相同的預期；另查兩端的 engine 與喚醒方式（D010） |

`cond` 變體：T003、T004、T005、T009、T014、T017、T020、T021、T030、T032、T035 另以 `--notify cond` 各跑一次（ID 加後綴 `c`）。

### 13.6 Suites

```
smoke    : T001 T002 T003 T006 T007 T012 T017(batch 8)       （每 engine < 1 分鐘）
scenario : T001–T018（含 c 後綴）
crash    : T020–T026（含 c 後綴）
stress   : T030–T032 T035（含 c 後綴）
sweep    : T036
large    : T033
soak     : T034
interop  : T040
```

主線使用 `scripts/test_all.py --engine c|cpp --suite <name> [--preset release|asan]`。`interop` 自己決定兩端的 engine，要單獨執行：`scripts/test_all.py --suite interop [--preset release|asan]`。`rust` 與 `all` 保留舊版三 engine 選擇語義，不屬於目前 Gate；Rust 未實作時，`all` 會因缺 engine 回報 `BLOCKED`。每個 scenario 有獨立 `out-dir`（`test-out/<engine>/<id>/`），失敗時保留並印出重跑指令。Harness 對每個 scenario 設外層 timeout，逾時視為 FAIL 並 kill 整個 process group。

整批執行若被外部工具中斷，可依 [D005](deviations.md#d005整批工具中斷後的測試續跑)

明確指定舊證據、來源 fingerprint 與原 harness 原始碼續跑。只沿用來源與參數未變、

已完成且重新驗證通過的案例；FAIL 不可自動重試，未完成案例須建立新 session。

報告須分列沿用與新執行數量，原中斷結果保留，完整案例集合驗證成功後才可 PASS。

### 13.7 libFuzzer target（僅 C）

`c/fuzz/fuzz_attach_recv.c`：把輸入位元組覆蓋到一份有效影像（capacity 8、payload 64）上，以 `ipc_endpoint_open_mem` attach；若成功，把 state 設為輸入指定的值，再對 Consumer 呼叫 32 次 `try_recv`、對 Producer 呼叫 32 次 `try_send`。Gate：先以 U13 的影像當 corpus 種子，執行 `-max_total_time=120`，無 crash、無 sanitizer 報告。Clang 沒有 libFuzzer runtime 時 `SKIPPED`（U13 仍是必過）。

---

## 14. 聚焦 Benchmark

Benchmark 用來展示可重現的量測方法與 C／C++ 在同一環境的觀察值，不宣稱某語言普遍較快，也不把 WSL 數字當作硬體效能承諾。

| ID | Engine | Capacity | Payload | Notify | 額外設定 |
|---|---|---:|---:|---|---|
| B1 | C、C++ | 1024 | 64 B | always | throughput |
| B3 | C、C++ | 1024 | 4096 B | always | throughput |
| B4 | C、C++ | 1024 | 64 B | poll | throughput |
| B8 | C、C++ | 1024 | 64 B | always | latency histogram；rate 100000 |

共同條件：Release、`--profile perf`、`--api copy --batch 1 --spin 0`、warmup 1 秒、量測 5 秒、每組各 3 次。每輪交換 C／C++ 執行次序；同輪使用相同主機與核心設定。記錄 commit、編譯器與 flags、kernel、CPU、affinity、完整參數及 raw 結果。失敗、無效資料與變異都保留說明，不挑樣本或補跑到符合預期。

`scripts/bench_all.py --profile showcase` 執行 24 次量測；raw JSON 放在 gitignore 的 `bench/results/`。`scripts/analyze_results.py` 產生 `bench/report/report.md` 與 CSV，保留所有樣本及中位數、最小值、最大值；B8 另列 latency 百分位。缺失或不完整資料標為 `INVALID`。正式那一批的原始結果另存 `reports/phase-8/evidence/raw.tar.gz`，全新 clone 才能重生報告。

Gate 要求兩個 engine、四種 workload 各有 3 筆有效結果、環境可追溯。小樣本只作描述性比較，不做顯著性或效能回歸結論。

## 15. 分階段計畫

Phase 0–8 已完成。每階段 Gate 通過、報告完成並提交後才進入下一階段。

### Phase 7 — C／C++ 跨語言互通

**讀**：§0、§5、§8.8、§9.7、§10、§11.1–§11.2、§12.2、§13.3、§13.5–§13.6。

**建立**：在 `scripts/test_all.py` 實作 interop suite。Controller 使用 Producer 所屬 engine；每案使用全新輸出目錄並沿用原 scenario 驗收。

**矩陣**：C/C、C/C++、C++/C、C++/C++ 四種有序 Producer／Consumer 配對；各跑 T003、T004、T017（`--batch 8`）、T021（`consumer:BEFORE_HEAD_RELEASE:1000`），並分別使用 `always`、`cond`，共 32 案。

**Gate**：32 案完整 PASS；檢查 exit、統計、payload verify、abort 結果與程序回收，不放寬原 scenario 判定；另查兩端的 engine 與喚醒方式（D010）。

### Phase 8 — 聚焦 Benchmark

**讀**：§9.5–§9.7、§10、§13 結果驗收規則、§14。

**建立**：`scripts/bench_all.py`、`scripts/analyze_results.py` 與固定 workload；只支援 B1、B3、B4、B8。不建立通用統計套件、socket baseline、hiccup 程式或 X1–X9 實驗。

**Gate**：`bench_all.py --profile showcase` 完成 24 次量測；兩個 engine、四種 workload 各 3 筆有效結果。保存所有樣本、環境與限制，不推論普遍效能或統計顯著性。

### Phase 9 — 面試展示與全新 clone 驗收

**讀**：§19、README、各階段報告摘要及限制；設計細節按需讀 learning guide。

**建立**：整理 README quick start 與能力展示；`docs/design-notes.md` 說明 ABI、等待協定、資源所有權、故障處理與保證邊界；`docs/interview-guide.md` 列出可重跑展示及常見追問。

**Gate**：新 clone 依 README 建置 C、C++ Release 並各自通過 smoke；跑完 32 案互通；benchmark 報告能由 raw records 重生；文件連結、命令與負面保證一致。

## 16. Interleaving model（Phase 1）

### 16.1 目的

在寫任何等待程式碼之前，窮舉驗證 §7 的等待協定、§6.2 的 EOS 判斷順序、D2 的自動 flush，並證明 checker 抓得到錯誤的變體。Python stdlib，`model/check.py` 加 `model/README.md`。

### 16.2 模型

- 三條 thread：
  - P：送 M 筆（可設定每 B 筆 flush 一次），滿了就走 `wait_writable`；送完後 flush，設共享旗標 `p_done = 1`，結束。
  - C：重複 peek → release；空了就走 `wait_readable`；收到 END_OF_STREAM 後結束。
  - K：等到 `p_done == 1` 後執行 `state = DRAINING` → bump `ne_epoch` → wake，結束。
- 參數組：`(capacity, M, B)` = (1, 2, 1)、(2, 3, 1)、(2, 3, 2)。
- 共享變數：`state`、`head`、`tail`、`ne_epoch`、`nf_epoch`、`ne_waiters`、`nf_waiters`、`slots[]`、`p_done`。
- 每條 thread 是 program counter 驅動的步驟序列，每步最多一次共享存取。
- 記憶體模型：
  - `SC`：每次存取立即生效。
  - `TSO`：每條 thread 有 FIFO store buffer。一般 store 進 buffer；「flush 最舊一筆」是可在任意時刻被排程的獨立步驟；load 先看自己的 buffer。`seq_cst store` 與 `fetch_add` 為「先清空自己的 buffer 再原子執行」。進入 futex 操作前清空自己的 buffer。
- `futex_wait(word, expected)`：原子步驟；值相等則進入 SLEEPING，否則繼續。**模型中沒有 timeout。**
- `futex_wake(word)`：喚醒睡在該 word 上的 thread。
- BFS 或 DFS 走訪所有可達狀態（狀態可 hash、去重）。

### 16.3 檢查的性質

- 無 deadlock：不存在「沒有任何可執行步驟、且不是三條 thread 都已結束」的狀態。
- 完整交付：C 結束時收到的序列恰為 `0 … M-1`。
- C 只讀已發布的 slot；P 只寫已釋放的 slot。

### 16.4 變體與預期結論

| 變體 | 記憶體模型 | 預期 |
|---|---|---|
| `always` | SC、TSO | PASS |
| `cond_seqcst`（§7.4） | SC、TSO | PASS |
| `always`、`cond_seqcst` 搭配 B = 2 | SC、TSO | PASS |
| `cond_plain_store`（tail / head / waiters 用一般 store） | TSO | **FAIL** |
| `cond_no_recheck`（登記 waiter 後不重新檢查） | SC | **FAIL** |
| `always_epoch_after_recheck`（先重新檢查再讀 epoch） | SC | **FAIL** |
| `eos_tail_then_state`（Consumer 先讀 tail 再讀 state） | SC | **FAIL**（訊息未完整交付） |
| `no_autoflush`（等待前不 flush；capacity 1、M 2、B 2） | SC | **FAIL**（deadlock） |

`check.py --all` 逐一輸出：變體、模型、參數、走訪狀態數、結論；預期 FAIL 的變體要印出反例 trace。任何結論與上表不符，整體 exit 非 0。

---

## 17. 延後的選配工作

Rust／loom、GenMC、PACKED_HOT、cached peer index、socket baseline、fan-in 與 MPMC 已撤出目前規格，沒有活躍 Gate 或自動待辦。Phase 9 完成後，只有重新確認面試價值、時間與驗收方法才另立提案；不得從舊 v3 直接續做。

## 18. Repository 結構

```
shm_ipc/
├── AGENTS.md
├── CLAUDE.md
├── HANDOFF.md
├── PROGRESS.md
├── README.md
├── docs/
│   ├── PLAN.md
│   ├── deviations.md
│   ├── design-notes.md       # Phase 9
│   ├── interview-guide.md    # Phase 9
│   ├── framework/
│   └── learning/
├── model/
├── c/
├── cpp/
├── scripts/
├── tests/
├── reports/
└── bench/
```

`.gitignore` 排除 `build/`、`test-out/`、`bench/results/` 與 Python 暫存檔；正式摘要和必要原始證據存於 `reports/`。

## 19. 完成定義

### 19.1 主線完成（Phase 0–9）

- Phase 0–6 的 PASS 依既有 PROGRESS 與報告保留。
- §16 模型符合預期；C 與 C++ 原 Gate 均完整通過。
- Phase 7 的 32 個 C／C++ 互通案例全 PASS。
- Phase 8 的 24 筆 benchmark 有完整 raw 結果、環境資訊及有限結論。
- Phase 9 在全新 clone 重建 C、C++，各自通過 smoke；README、設計說明與展示命令可重做。
- 未執行或只有局部執行的項目標示 SKIPPED、PARTIAL 或 NOT_STARTED，不可寫成 PASS。

### 19.2 README 必須說明的保證邊界

- Crash 後不保證訊息交付；不提供 exactly-once，也不修復舊 session。
- 僅支援 x86-64 little-endian Linux；互通只在目前平台驗證。
- 對不可信對端的防禦僅涵蓋 §6.5 明列條件；不保證惡意對端下的 liveness。
- Model 只涵蓋 §16 實際窮舉的小參數與簡化記憶體模型；原生測試不證明任意排程或弱序正確。
- ALWAYS 發布會呼叫 futex_wake；POLL try 路徑不進 futex；阻塞 API 不宣稱 lock-free。
- WSL2 數據只供同一環境的相對比較，不外推至其他硬體或一般效能。
