# Shared-Memory IPC Engine — Claude Code 實作方案（最終版 v3）

C11 / C++20 / Rust 三套獨立實作 · Linux user space · WSL2 Ubuntu 26.04 · RAM 12 GiB
修訂：2026-11-11（取代 v2 與 2026-11-10 版 HTML 規格）

> 本檔是唯一權威規格。放進 repo 的 `docs/PLAN.md`。Claude Code 每個 Phase 只需讀 §0、§15 的該 Phase，以及它「讀」欄列出的章節。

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
- R2 **三語言核心互不依賴**：不得跨語言 FFI、不得 link 另一語言的 library。共用的只有本檔、test vectors、Python 腳本。（§8.8 的互通測試是「不同語言的 process 共用一塊記憶體」，不是共用程式碼。）
- R3 **Baseline 不可被實驗改壞**：實驗功能一律由執行期參數或獨立目錄隔離（§12.1）。每加一個功能，先跑該功能的測試，再跑完整 regression。
- R4 **不虛構結果**：沒執行過的測試不得寫 PASS。環境不足寫 `SKIPPED` 加原因；`SKIPPED` 不等於 `PASS`。
- R5 **規格有錯或做不到時**：停下來，把原因與最小修改方案寫進 `docs/deviations.md`，再照修改方案做。不得默默換演算法。
- R6 **相依套件**：C / C++ 只用標準函式庫與 Linux API。Rust 執行期只允許 `libc`；`loom` 只能出現在 `cfg(loom)` 之下。Python 只用 stdlib，`matplotlib` 選配。
- R7 **語言慣例**：程式輸出、log、錯誤訊息、JSON key 用英文；程式註解與文件用台灣繁體中文。
- R8 **協定檢查不可用 `assert()`**：Release build 帶 `-DNDEBUG`。所有協定 / 參數檢查用一般 `if` 回傳 Status。
- R9 **不自行使用 sudo**：缺套件時印出安裝指令，把 Phase 標為 `BLOCKED`。
- R10 **所有 syscall 都經過 L0 `sys` 模組**（§4.1）。其他模組不得直接呼叫 syscall。這是 §13.4 syscall 掃描的前提。
- R11 **外部工具的用法以當下官方文件為準**：`loom`、GenMC、libFuzzer、`futex_waitv` 的版本與參數，實作前先查文件確認；與本檔不符時依 R5 記錄。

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

同一台機器上，一個 Producer process 與一個 Consumer process 透過 sealed memfd 上的有界 SPSC ring 傳遞訊息；以 shared futex 做阻塞等待；由 Controller process 管理啟動、正常排空、crash abort。三種語言各寫一套，跑同一份測試與 benchmark，並可互相搭配。

技術主軸：**跨程序 lock-free 同步、memory ordering 的模型檢查、futex 等待協定、不信任對端的防禦、系統化故障注入、可重現的效能量測方法、三語言工程成本比較**。

### 1.2 Non-Goals（禁止加入）

- 任何 storage 方向：disk persistence、WAL、durable replay、file I/O data path、io_uring、block-device 風格的 workload 或命名。
- 「request ring + completion ring」成對的雙向佇列設計。
- Network IPC、RPC framework、message broker、service discovery daemon。
- Docker、K8s、kernel module、eBPF、硬體 PMU（`perf`）量測、huge pages。
- SHM 內的動態配置器、ring resize、x86-64 以外的架構。
- Crash 後原地修復舊 session、exactly-once crash delivery。
- 用 qemu 模擬 ARM 來「驗證弱記憶體序」（TCG 不會重現弱序行為；改用 §16、§11.3 的模型檢查）。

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
| D6 | 共享記憶體用 `memfd_create` + seals，fd 由 exec 繼承：worker 的 **fd 3 = control socket、fd 4 = memfd**。不使用 `shm_open` 與名稱。 | 沒有名稱就沒有「Controller 在 unlink 前 crash 留下殘留物」這類問題，也不需要清理工具；`F_SEAL_SHRINK` 讓對端無法用 truncate 造成 SIGBUS。選繼承而非 `SCM_RIGHTS`：三語言少寫一套 cmsg 程式碼。 |
| D7 | 對端視為**不可信**：所有從共享記憶體讀出的值只讀一次到區域變數、檢查範圍後才使用；header 的不變欄位在 attach 時複製到 endpoint 私有狀態，之後不再從共享區讀。 | 防 double-fetch 與越界。保證範圍見 §6.5。 |
| D8 | Benchmark 量測區間用共享欄位 `bench_phase` 標記。 | 不需要用控制訊息打斷 hot path。 |
| D9 | Crash 注入由 worker 在注入點 `kill(getpid(), SIGKILL)`；另有以 L0 syscall 計數觸發的 `--crash-at-syscall`。 | 不需要外部握手或 ptrace，三語言一致、可重現。 |
| D10 | Controller 以 control socket 的 EOF 偵測 worker 死亡，再 `wait4`。 | 不需要 SIGCHLD handler。前提：fd 不外洩（§8.2）。 |
| D11 | Worker 不寫 `lifecycle_state`；協定錯誤時送 `FATAL`，由 Controller abort。 | State 只有一個 writer。 |
| D12 | 任何 worker 以 signal 或非 0 結束，session 一律 ABORTED，即使它已送出 DONE。 | 判定規則單一，syscall 掃描的預期結果才能一致。 |
| D13 | 統計用檔案輸出（每個 process 一個 JSON），由 Python 合併。 | C / C++ / Rust 不需要解析 JSON。 |
| D14 | 時鐘一律 `CLOCK_MONOTONIC`；延遲拆解用兩個 histogram（全部樣本 / 剛從 futex 醒來的樣本），不用 `rdtscp`。 | 不需要 TSC 校正；仍能分開 fast path 與 wake path。 |
| D15 | `ftruncate` 後一定 `posix_fallocate`，再加 seals。 | 延遲配置在記憶體不足時會於寫入時 SIGBUS。 |
| D16 | Lost-wakeup 測試把等待切片設為 5000 ms，並統計 `late_ready`。 | 預設 50 ms 切片會把 lost wakeup 偽裝成延遲尖峰。 |
| D17 | C++ 用 `std::atomic_ref<T>` 包 mapping 內的純整數欄位。 | `std::atomic<T>` 不是 implicit-lifetime type；futex word 也維持是單純的 `uint32_t`。 |
| D18 | 64-bit position 不處理 wraparound。提供 `--initial-position` 測 32-bit 截斷。 | 溢位需數萬年；常見 bug 是 index 被截成 32-bit。 |
| D19 | 等待協定先寫 Python model checker（Phase 1），通過後才寫任何語言的等待程式碼。`COND` 與 `ALWAYS` 在各語言的等待階段一起實作。 | 協定先被窮舉驗證，不需要事後回頭改三套。 |
| D20 | Rust 的 queue / wait 邏輯對 `Region` trait 泛型，讓同一份程式碼可在 `loom` 下執行。 | x86 是 TSO，release / acquire 用錯在實機上測不出來；loom 是唯一能在本環境檢查這類錯誤的手段。 |
| D21 | C / C++ 的核心可在「呼叫端提供的記憶體」上運作（不經 fd）。 | 讓 corrupt 測試、libFuzzer、GenMC 能直接餵記憶體影像。 |
| D22 | 多 worker 拓樸（fan-in、MPMC）只做 C 版，放 `experimental/`，共用一個獨立的多 worker controller。 | 把 SPSC controller 泛化成 N 個 worker 會動到已凍結的核心。 |
| D23 | False-sharing（`PACKED_HOT`）與 cached peer index 只做 C 版。 | 比較的是 layout / 演算法，不是語言。 |
| D24 | 不做：Miri、TSan 跑多程序、ptrace、`SCM_RIGHTS`、`rdtscp`、30 分鐘 soak 當 Gate、全參數矩陣 benchmark。 | 各有更簡單且等效的替代（見對應章節），或在本環境不可用。 |
| D25 | Status 名稱用 `END_OF_STREAM`。 | `EOF` 是 C stdio 巨集。 |

---

## 3. 環境與資源

### 3.1 硬性前提（Phase 0 不符即停止）

- `uname -m` = `x86_64`，little-endian，page size 4096。
- `nproc` ≥ 2（建議 ≥ 4；hiccup 偵測需要第 3 顆 CPU）。
- GCC ≥ 12、Clang（含 libFuzzer runtime；沒有則 fuzz 項目 SKIPPED）、CMake ≥ 3.22、Python ≥ 3.10、rustc stable ≥ 1.75、cargo。
- `MemAvailable` ≥ 2 GiB。
- Repo 放在 WSL 的 Linux 檔案系統，不可放 `/mnt/c`。

### 3.2 安裝指令（缺套件時印給使用者）

```bash
sudo apt-get update && sudo apt-get install -y build-essential cmake ninja-build \
  clang rustc cargo python3 python3-matplotlib gdb strace
```

### 3.3 資源上限

- 編譯平行度上限 `-j4`。
- 測試預設循序執行；同時最多 2 個 session。
- 最大單一 mapping：`capacity=65536, max_payload=4096` → 272,633,856 bytes（約 260 MiB），只在 `large` suite 執行；執行前要求 `MemAvailable` ≥ 1 GiB，不足則 `SKIPPED`。
- 所有 mapping 使用 `MAP_SHARED | MAP_POPULATE`。

### 3.4 Capability probe（每語言各自實作 `probe --json`）

1. `memfd_create(MFD_CLOEXEC | MFD_ALLOW_SEALING)` 成功；加上 `F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL` 後 `ftruncate` 會失敗。
2. fork + exec 的子 process 經繼承的 fd 映射同一塊記憶體，改 32 / 64-bit atomic，父 process 讀到。
3. Atomic 為 lock-free（C：`ATOMIC_LLONG_LOCK_FREE == 2`；C++：`atomic_ref<uint64_t>::is_always_lock_free`；Rust：`cfg(target_has_atomic = "64")`）。
4. Shared futex：WAIT 後被另一 process WAKE；值不符回 `EAGAIN`；timeout 回 `ETIMEDOUT`。
5. `sched_setaffinity` 可用。
6. `futex_waitv` 是否可用（不可用只記錄；Phase 11 的 fan-in 會 SKIPPED）。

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

只支援 x86-64 little-endian。Header 固定 4096 bytes。共享區內不得有 pointer、動態容器、vtable、mutex 物件。三語言的 layout 與存取寬度完全相同，因此可互通（§8.8）。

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
| 0x02C | 4 | `flags`（bit0 = `PACKED_HOT`，僅 C 版 Phase 10；其餘必須為 0） | 唯讀 |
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

`flags` 有 `PACKED_HOT` 時（僅 C 版）：`head`=0x100、`tail`=0x108、`not_empty_epoch`=0x110、`not_full_epoch`=0x114、兩個 waiters=0x118 / 0x11C。C++ / Rust 遇到任何非 0 的 `flags` 一律回 `ABI_MISMATCH`。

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
I10 任何等待（spin 或 futex）最多每 50 ms 檢查一次 state 與 control fd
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

Lease 生命週期：`claim` 回傳的指標只在 `stage / cancel` 之前有效；`peek` 回傳的指標只在 `defer / unpeek` 之前有效。Rust 以借用 `&mut self` 的 guard 型別強制；C++ 以 move-only RAII 型別；C 以旗標在執行期檢查。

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

### 6.4 Status 碼（三語言數值相同）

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

`wait_slice_ms` 預設 50，可用 `--wait-slice-ms` 調整（測試用）。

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

`--spin N`：固定上限 N（預設 0）。`--spin auto`：自適應，三語言演算法相同：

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

因為 argv、fd 編號、控制 frame、ABI、統計檔 schema 都由本檔固定，任一語言的 Controller 可用 `--producer-exe / --consumer-exe` 啟動另一語言的 worker。互通只在本平台驗證（§13.5 T040）。`PACKED_HOT` 與 `cache_peer` 不參與互通。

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

每語言一個執行檔：`ipc-c`、`ipc-cpp`、`ipc-rust`。參數錯誤印英文訊息，exit 1。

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
- Endpoint 內快取指向 head / tail / epoch / waiters 的指標（Phase 10 的 `PACKED_HOT` 只改這組指標）。
- 錯誤路徑用單一 `cleanup:` 標籤；每個 fd / mapping 的擁有者唯一。
- CPU pause 用 `__builtin_ia32_pause()`。

API 外型（名稱固定；C++ / Rust 語意比照）：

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

### 11.3 Rust（stable，edition 2021）

- 執行期唯一相依：`libc`。`Cargo.lock` 進版控。參數解析與 JSON 輸出手寫。
- `#![deny(unsafe_op_in_unsafe_fn)]`。`unsafe` 只允許在 `sys.rs`、`region_mmap.rs`、`controller.rs` 的 `pre_exec`；每個 `unsafe` 區塊上方寫 `// SAFETY:`，說明對齊、生命週期、aliasing、跨程序假設。
- **`Region` trait（D20）**：`queue.rs` 與 `wait.rs` 對 `R: Region` 泛型，自身不含 `unsafe`。

  ```
  mem.rs：#[cfg(not(loom))] 重新匯出 std::sync::atomic::{AtomicU32, AtomicU64, Ordering}
          #[cfg(loom)]      重新匯出 loom::sync::atomic 的同名型別

  trait Region {
      fn state(&self) -> &AtomicU32;      fn head(&self) -> &AtomicU64;   fn tail(&self) -> &AtomicU64;
      fn ne_epoch(&self) -> &AtomicU32;   fn ne_waiters(&self) -> &AtomicU32;
      fn nf_epoch(&self) -> &AtomicU32;   fn nf_waiters(&self) -> &AtomicU32;
      fn slot_write<T>(&self, pos: u64, f: impl FnOnce(SlotMut) -> T) -> T;
      fn slot_read<T>(&self, pos: u64, f: impl FnOnce(SlotRef) -> T) -> T;
      fn futex_wait(&self, word: &AtomicU32, expected: u32, timeout_ns: u64) -> WaitResult;
      fn futex_wake(&self, word: &AtomicU32, n: u32);
  }
  ```

  - `MmapRegion`（正式）：atomic 由對齊正確的 raw pointer 轉成參考；slot 只用 raw pointer 與 `ptr::copy_nonoverlapping` 存取。
  - `LoomRegion`（僅 `cfg(loom)`）：atomic 為 loom 型別；每個 slot 是 `loom::cell::UnsafeCell`（loom 會回報未同步的併發存取）；futex 以 loom 的 `Mutex + Condvar` 模擬（wait：持鎖下比對值，相等才 `wait`；wake：持鎖 `notify_all`；不模擬 timeout）。
- `Producer`、`Consumer` 不實作 `Clone`、不 `Sync`；方法取 `&mut self`。`SendLease<'a>`：`stage(self, len)`，Drop = cancel。`RecvLease<'a>`：Drop = defer。
- **Typestate**：creator 端 `Session<Ready> → start() → Session<Running> → stop() → Session<Stopping> → drain() → Session<Draining> → finish()`；任何狀態皆可 `abort(self)`。非法轉移在編譯期被擋下。
- Spawn：`std::process::Command` + `CommandExt::pre_exec`，其中只做 `dup2`（async-signal-safe）；fd 先搬到 ≥ 10（§8.2）。
- CPU pause 用 `std::hint::spin_loop()`；futex 位址用 `AtomicU32::as_ptr()`。
- 檢查：`cargo clippy -- -D warnings`、`cargo test`。

**Loom 測試**（`rust/tests/loom_spsc.rs`，整檔 `#![cfg(loom)]`；以 `RUSTFLAGS="--cfg loom" cargo test --release --test loom_spsc` 執行；相依寫在 `[target.'cfg(loom)'.dependencies]`；自訂 cfg 需在 `Cargo.toml` 的 `check-cfg` 宣告）：

| ID | 內容 | 預期 |
|---|---|---|
| LM1 | `poll`，capacity 2，送收 3 筆 | FIFO 正確，無併發存取回報 |
| LM2 | `always`，capacity 1，送收 2 筆，兩端都可能進入等待 | 必定結束（無 deadlock） |
| LM3 | `cond`，同 LM2 | 必定結束 |
| LM4 | `poll`，capacity 2，Producer `stage` 2 筆後 `flush` 一次 | FIFO 正確 |
| LM5 | 加 `--cfg ipc_bug_relaxed_tail`（tail 改用 `Relaxed` store）跑 LM1 | **必須失敗** |
| LM6 | 加 `--cfg ipc_bug_no_recheck`（登記 waiter 後不重新檢查）跑 LM3 | **必須失敗** |

`scripts/run_loom.py` 逐一執行並比對預期；每個測試設 `LOOM_MAX_PREEMPTIONS=3`，單一測試超過 10 分鐘視為需縮小參數（依 R5 記錄）。兩個 `ipc_bug_*` cfg 只允許影響 `queue.rs / wait.rs` 內各一行，且正式 build 不得帶這些 cfg。

### 11.4 Build

| Preset | 用途 | Flags |
|---|---|---|
| `release` | 測試與 benchmark | C / C++：`-O3 -DNDEBUG -g`；Rust：`--release` |
| `asan` | scenario、crash、corrupt | C / C++：`-O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer` |
| `tsan` | 僅單元測試中的雙執行緒 queue 測試 | C / C++：`-O1 -g -fsanitize=thread` |
| `fuzz` | 僅 C 的 libFuzzer target（Clang） | `-O1 -g -fsanitize=fuzzer,address,undefined` |

- 一律 `-Wall -Wextra -Wshadow -Wconversion -Werror`。
- 不用 `-march=native`、不開 LTO（三語言一致；寫進 benchmark 報告）。
- 產物路徑：`build/c/<preset>/ipc-c`、`build/cpp/<preset>/ipc-cpp`、`rust/target/release/ipc-rust`。

---

## 12. 功能相容性與已知陷阱

### 12.1 功能隔離方式與組合

| 功能 | 隔離方式 | 可組合 | 限制 |
|---|---|---|---|
| `notify=poll / always / cond` | header 欄位，session 固定 | 全部 | `poll` 忽略 `--spin` |
| `--spin N / auto` | endpoint 私有 | `always`、`cond` | 不改變共享狀態 |
| `--api lease`、`--batch N` | worker 私有；核心原語相同 | 全部 | 進入等待前自動 flush（D2） |
| `--latency` | worker 私有 | 全部 | 不與 throughput 數字放同一張表 |
| `--crash-at`、`--crash-at-syscall`、`--chaos`、`--hook` | 執行期參數，預設關閉；hot path 只有一個可預測分支 | 全部 | benchmark 不得帶這些參數；只套用 session 0 |
| `--producer-exe / --consumer-exe` | Controller 參數 | 除 `packed_hot`、`cache_peer` 外全部 | 只在本平台驗證 |
| `PACKED_HOT`（`--hook packed_hot=1`） | header `flags` bit0 | 僅 C 版 | C++ / Rust 拒絕 attach |
| cached peer index（`--hook cache_peer=1`） | C 版 endpoint 私有 | 僅 C 版 | 不改 layout |
| Fan-in、MPMC | `experimental/`，各自的 magic 與 controller | 與 SPSC 無共用執行路徑 | 只能以 library 方式使用 C 版 L0–L3，不得修改 |
| Socket baseline、hiccup | `experimental/`、`tools/` | 無 | 不納入語言比較表 |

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
11. 所有等待迴圈每 50 ms 內至少檢查一次 state 與 control fd。
12. `DRAINING` 只能在收到 `PRODUCER_DONE` 之後設定；worker 異常一律走 ABORTED。
13. Abort / cleanup 可重複呼叫；`munmap` 與 `close` 各只做一次。
14. `FUTEX_PRIVATE_FLAG` 不得出現（Gate 以 `grep -ri "FUTEX_PRIVATE\|_PRIVATE_FLAG"` 驗證為空）。
15. Rust 的 `Command` 會繼承未設 `CLOEXEC` 的 fd：自行建立的 fd 一律帶 `CLOEXEC`。
16. Controller 寫 `controller.json` 前必須已 `wait4` 回收所有 worker。
17. 所有阻塞 syscall（`recv`、`poll`、`wait4`、`clock_nanosleep`）都要處理 `EINTR`：重試，且不重設期限。
18. L0 的 syscall 計數不含時鐘讀取；計數與比較放在每個包裝函式的最前面。
19. Benchmark 與測試的 worker 用同一份程式碼路徑，只差 `--profile`。
20. Core 階段（Phase 2 / 6a / 7a）的 `session_set_state` 與 notify 先是空的通知；等待階段補上後，state 矩陣測試（U8）要重跑。

---

## 13. 測試

### 13.1 測試分層

| 層 | 位置 | 內容 |
|---|---|---|
| Model | `model/`（Python） | 等待與 EOS 協定的 interleaving 窮舉（§16） |
| Unit | 各語言原生（CTest / `cargo test`） | L0–L3，單一 process 內 |
| Loom | `rust/tests/loom_spsc.rs` | Rust 核心在 C11 記憶體模型下的窮舉（§11.3） |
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
- U17 自適應 spin：以固定的 `(satisfied, k)` 序列餵 `spin_feedback`，三語言得到相同的 `L` 序列（測試向量由 `scripts/ipc_pattern.py --spin-vectors` 產生）。

### 13.3 注入機制

`--hook NAME=VALUE`：

| Hook | 作用 |
|---|---|
| `consumer_pre_wait_sleep_ms` / `producer_pre_wait_sleep_ms` | 在 `hook(PRE_WAIT)` 處睡指定毫秒（只在第一次等待） |
| `producer_start_delay_ms` / `consumer_start_delay_ms` | 收到 START 後延遲進入 data plane |
| `cache_peer`、`packed_hot`（僅 C，Phase 10） | 見 §12.1 |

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
| T040 | 互通：producer / consumer 執行檔的 9 種組合（Controller 用 producer 那個語言）× {T003、T004、T017 的 `--batch 8`、T021 的 `consumer:BEFORE_HEAD_RELEASE:1000`} × `always` / `cond` | 與原 scenario 相同的預期 |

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

`scripts/test_all.py --engine c|cpp|rust|all --suite <name> [--preset release|asan]`。每個 scenario 有獨立 `out-dir`（`test-out/<engine>/<id>/`），失敗時保留並印出重跑指令。Harness 對每個 scenario 設外層 timeout，逾時視為 FAIL 並 kill 整個 process group。

整批執行若被外部工具中斷，可依 [D005](deviations.md#d005整批工具中斷後的測試續跑)
明確指定舊證據、來源 fingerprint 與原 harness 原始碼續跑。只沿用來源與參數未變、
已完成且重新驗證通過的案例；FAIL 不可自動重試，未完成案例須建立新 session。
報告須分列沿用與新執行數量，原中斷結果保留，完整案例集合驗證成功後才可 PASS。

### 13.7 libFuzzer target（僅 C）

`c/fuzz/fuzz_attach_recv.c`：把輸入位元組覆蓋到一份有效影像（capacity 8、payload 64）上，以 `ipc_endpoint_open_mem` attach；若成功，把 state 設為輸入指定的值，再對 Consumer 呼叫 32 次 `try_recv`、對 Producer 呼叫 32 次 `try_send`。Gate：先以 U13 的影像當 corpus 種子，執行 `-max_total_time=120`，無 crash、無 sanitizer 報告。Clang 沒有 libFuzzer runtime 時 `SKIPPED`（U13 仍是必過）。

---

## 14. Benchmark

### 14.1 共同條件

- `release` preset；`--profile perf`；`--duration-s 5 --warmup-s 1`；每組 5 runs；engine 順序每輪隨機。
- `scripts/bench_all.py` 用 `lscpu -p=CPU,CORE` 選兩顆不同 core 的 CPU 做 pinning；有第 3 顆不同 core 的 CPU 時給 hiccup 偵測用。
- 每個 run 中途由 Python 讀一次 `/proc/<pid>/smaps_rollup` 取 PSS（pid 來自 `live.json`；讀不到就留空）。
- 每筆結果記錄：run id、git commit、engine、完整參數、compiler / rustc 版本與 flags、kernel、CPU 型號、nproc、pinning。

### 14.2 核心語言比較（三 engine，`--api copy --batch 1 --spin 0`）

| ID | capacity | payload | notify | 其他 |
|---|---|---|---|---|
| B1 | 1024 | 64 | always | |
| B2 | 1024 | 256 | always | |
| B3 | 1024 | 4096 | always | |
| B4 | 1024 | 64 | poll | |
| B5 | 1024 | 4096 | poll | |
| B6 | 64 | 64 | always | |
| B7 | 65536 | 64 | always | |
| B8 | 1024 | 64 | always | `--latency --rate 100000` |
| B9 | 1024 | 64 | poll | `--latency --rate 100000` |
| B10 | 64 | 256 | always | `--consumer-delay-us 50 --consumer-delay-every 1` |
| B11 | 1024 | 256 | always | `--burst 512 --burst-gap-us 2000` |

11 組 × 3 engine × 5 runs，約 20 分鐘。`--profile smoke`：B1、B4、B8，各 1 run、`--duration-s 1`。

### 14.3 A/B 實驗（各自獨立成表，不混入 14.2）

| 組 | 內容 | Engine | Phase |
|---|---|---|---|
| X1 | B8 搭配 `--spin 0 / 100 / 1000 / 10000 / auto` | 三者 | 9 |
| X2 | B3、B5 的 `--api copy` 對 `lease` | 三者 | 9 |
| X3 | B1、B3、B8、B10 的 `always` 對 `cond` | 三者 | 9 |
| X4 | B1、B4、B8 的 `--batch 1 / 8 / 64` | 三者 | 9 |
| X5 | B4 的 padded 對 `PACKED_HOT` | C | 10 |
| X6 | B4 的 cached peer index 開 / 關 | C | 10 |
| X7 | Unix socket baseline 對應 B1–B3 | C | 10 |
| X8 | N 個 producer 對 1 個 consumer（N = 2、4）：fan-in 對 MPMC | C | 11 |
| X9 | MPMC：1P1C、2P2C、4P4C | C | 11 |

### 14.4 指標定義

| 指標 | 定義 |
|---|---|
| Throughput | `consumer.measure.count / ((t_end_ns - t_start_ns) / 1e9)` |
| Bandwidth | `consumer.measure.bytes / 秒`（MiB/s，只算 payload） |
| Latency P50 / P95 / P99 / P99.9 | 由 `latency_hist` 計算，回報 bucket 上界；`latency_hist_after_wait` 另列一欄 |
| 平台 hiccup P99 / max | 同一時段 `tools/hiccup` 的輸出，列在 latency 旁邊 |
| CPU-sec per million msgs | 兩個 worker 的 `(utime + stime)` 總和 / `(consumer.count / 1e6)`（分子分母都取整個 session） |
| Context switches | 兩個 worker 的 `nvcsw + nivcsw` |
| Futex 次數 | 兩端 `futex_waits`、`futex_wakes` |
| Memory | `shm_bytes` 與取樣到的 PSS |

彙整：每組取 5 runs 的中位數、最小、最大、變異係數。任何 run 的 `result != OK` 或 verify 非 0，該組標為 INVALID。

### 14.5 Hiccup 偵測（`tools/hiccup.c`）

`hiccup --cpu N --duration-s F --out FILE`：pin 在指定 CPU，忙迴圈連續讀 `CLOCK_MONOTONIC`，把相鄰兩次讀數的差值（ns）記入 §9.6 格式的 histogram，輸出 JSON（含 `max_ns`）。`bench_all.py` 在每個 latency run（B8、B9、X1）期間同時執行。沒有第 3 顆 CPU 時 `SKIPPED`。用途：把 WSL2 hypervisor 造成的停頓與 IPC 本身的延遲分開呈現。

### 14.6 回歸比較（`scripts/bench_compare.py`）

`bench_compare.py --base DIR_A --new DIR_B`：對每個（組別、engine）的 throughput，以 Mann-Whitney U 的精確檢定（n ≤ 8 時列舉全部排列；stdlib 實作）比較兩批 runs。判定為回歸：兩尾 p < 0.05 且中位數下降超過 5%。輸出表格；有回歸時 exit 1。Phase 10 的 Gate 用它確認 C 版的 B1、B4 相對 `bench/baseline/` 沒有回歸。

### 14.7 報告

`scripts/analyze_results.py --input bench/results --output bench/report` 產生 `report.md`、`summary.csv`，有 matplotlib 時另出 PNG。固定包含：

- 環境與方法；「WSL2 數值只代表本機相對比較」的聲明。
- §14.2 的表與各 A/B 表。
- 工程成本表：每語言的 LOC（`src` 與 tests 分列）、Rust `unsafe` 區塊數、開發過程實際修掉的缺陷數（取自 git log / `docs/deviations.md`）。
- 驗證覆蓋表：model、loom、corrupt、fuzz、sweep、chaos 各自跑了什麼、結果如何。

---

## 15. 分階段計畫

### Phase 0 — 環境與骨架

**讀**：§0–§4、§9.1、§9.6、§18、§19。
**建立**：repo 結構、`CLAUDE.md`、`PROGRESS.md`、`docs/PLAN.md`（本檔）、`.gitignore`、`scripts/probe_environment.py`（§3.1 檢查與版本蒐集 → `reports/environment.json`）、`scripts/ipc_pattern.py`（pattern、histogram、spin 測試向量；含 `--selftest`）。
**Gate**：
```
python3 scripts/probe_environment.py          # exit 0，否則 BLOCKED 並印安裝指令
python3 scripts/ipc_pattern.py --selftest
```

### Phase 1 — Interleaving model

**讀**：§6.2、§7、§8.4、§16。
**建立**：`model/check.py`、`model/README.md`。
**Gate**：`python3 model/check.py --all` 的每個結論與 §16.4 一致。若某個預期 PASS 的變體 FAIL：代表本檔的協定有錯，依 R5 處理，**不得**進入 Phase 2。

### Phase 2 — C：sys、layout、region、session、lease 核心

**讀**：§5、§6、§11.1、§11.4、§12.2、§13.2。
**建立**：C 的 L0–L2（含 syscall 計數、memfd + seals、兩種 region 來源）、`probe`、`selftest pattern`、`selftest corrupt`、CMake 的 `release / asan / tsan` preset、U1–U10、U13、U16；U14 先只做 `poll`。此階段 notify 是空函式。
**Gate**：
```
python3 scripts/build_all.py --engine c --preset release,asan,tsan
ctest：release 與 asan 全過；tsan 跑 U14(poll) 無報告
build/c/asan/ipc-c selftest corrupt --seed 1 --iters 200000
build/c/release/ipc-c probe --json            # 必要 capability 全為 true
```

### Phase 3 — C：等待與通知

**讀**：§7、§13.3。
**建立**：L3（`poll / always / cond`）、`*_until`、`wait_*`（含自動 flush）、`--spin N|auto`、`wait_slice_ms`、PRE_WAIT hook、chaos、統計計數。補 U8 重跑、U11、U12、U14（全部模式）、U15、U17。
**Gate**：ctest 三個 preset 全過；陷阱 14 的 `grep` 為空。

### Phase 4 — C：Controller、worker、CLI

**讀**：§8、§9、§10、§12.2。
**建立**：L4–L6 全部；統計檔與 `controller.json`；`--crash-at`、`--crash-at-syscall`；`--sessions`；`--producer-exe / --consumer-exe`。
**Gate**（結果寫進報告）：
```
ipc-c run --messages 100000 --varlen --out-dir /tmp/p4a                        # exit 0
ipc-c run --messages 100000 --varlen --batch 8 --notify cond --out-dir /tmp/p4b
ipc-c run --duration-s 2 --warmup-s 0.5 --profile perf --out-dir /tmp/p4c
ipc-c run --messages 100000 --crash-at producer:AFTER_TAIL_PUBLISH:500 --out-dir /tmp/p4d   # exit 2
```

### Phase 5 — Harness、C 全套驗證、規格凍結

**讀**：§13.4–§13.7。
**建立**：`tests/scenarios.json`、`scripts/test_all.py`、`scripts/sweep_syscalls.py`、`scripts/build_all.py` 完整版、`c/fuzz/`。
**Gate**：
```
python3 scripts/test_all.py --engine c --suite smoke,scenario,crash,stress
python3 scripts/test_all.py --engine c --suite scenario,crash --preset asan
python3 scripts/test_all.py --engine c --suite sweep
python3 scripts/test_all.py --engine c --suite large,soak        # large 可 SKIPPED（註明原因）
libFuzzer 120 秒（或 SKIPPED）
```
通過後打 tag `spec-freeze-v1`。之後若需改 §5–§10 的行為，必須先寫 `docs/deviations.md` 並同步改三語言。

### Phase 6 — C++20 獨立實作

**讀**：§11.2 加 Phase 2–4 的章節。
**分三步，每步跑對應的 unit test**：6a 核心（比照 Phase 2）→ 6b 等待（比照 Phase 3）→ 6c runtime（比照 Phase 4）。
**Gate**：Phase 5 的指令改 `--engine cpp`（不含 libFuzzer）；`selftest corrupt` 在 asan 下通過；`grep` 確認 `cpp/` 沒有任何對 `c/` 的 include / link。

### Phase 7 — Rust 獨立實作與 loom

**讀**：§11.3 加 Phase 2–4 的章節。
**分四步**：7a `Region` trait、`MmapRegion`、核心、typestate → 7b 等待 → 7c runtime → 7d `LoomRegion` 與 LM1–LM6。
**Gate**：
```
cargo build --release && cargo test && cargo clippy -- -D warnings
target/release/ipc-rust selftest corrupt --seed 1 --iters 200000
python3 scripts/test_all.py --engine rust --suite smoke,scenario,crash,stress,sweep,large,soak
python3 scripts/run_loom.py                    # LM1–LM4 通過；LM5、LM6 如預期失敗
```
報告另列每個 `unsafe` 區塊的位置與 SAFETY 摘要。Loom 若因工具限制無法表達某個測試：該項 `SKIPPED` 並說明，其餘照常。

### Phase 8 — 跨語言互通

**讀**：§8.8、§13.5 的 T040。
**建立**：`test_all.py` 的 interop suite。不得為了互通而修改任何語言的核心；發現不一致時，以本檔為準修正偏離的那一方。
**Gate**：`python3 scripts/test_all.py --suite interop` 全過。

### Phase 9 — Benchmark 與報告

**讀**：§14。
**建立**：`scripts/bench_all.py`、`scripts/analyze_results.py`、`scripts/bench_compare.py`、`tools/hiccup.c`、`bench/workload.json`（§14.2、X1–X4）。
**Gate**：
```
python3 scripts/bench_all.py --profile smoke
python3 scripts/bench_all.py --profile standard
python3 scripts/analyze_results.py --input bench/results --output bench/report
python3 scripts/bench_compare.py --base <同一批> --new <同一批>      # 自我比較必須無回歸（檢查工具本身）
```
`report.md` 內沒有 INVALID 的組別；變異係數超過 15% 的組別註明並重跑一次。把本批結果另存為 `bench/baseline/`。

### Phase 10 — C 版實驗：PACKED_HOT、cached peer index、socket baseline

**建立**：
- `flags` bit0 與對應的指標表；`--hook packed_hot=1`。
- `--hook cache_peer=1`：Producer 快取 head、Consumer 快取 tail，只有在快取值顯示 full / empty 時才重新 acquire 讀取；範圍檢查只在重新讀取時做。
- `experimental/socket_baseline/`：單一 C 程式，父 process fork 出 producer 與 consumer，以 `socketpair(AF_UNIX, SOCK_SEQPACKET)` 傳相同格式的 payload，支援 `--max-payload`、`--duration-s`、`--warmup-s`、`--messages`，輸出同 schema 的統計檔（只填適用欄位）。

**Gate**：C 的 smoke + scenario + crash 重跑全過；T003、T017、T030 另以 `packed_hot=1`、`cache_peer=1` 各跑一次通過；X5–X7 產出；`bench_compare.py` 對 `bench/baseline/` 的 B1、B4（C）無回歸。

### Phase 11 — C 版多 worker 拓樸：fan-in 與 MPMC

**讀**：§17。
**建立順序**：`experimental/common/`（多 worker controller）→ `experimental/fanin/` → `experimental/mpmc/`。
**Gate**：§17.3 與 §17.7。任一項失敗或無法穩定：程式碼留在 `experimental/`，報告標示未通過，主線不受影響。

### Phase 12 — GenMC（選配，限時）

**讀**：R11。
**建立**：`c/verify/genmc_spsc.c`：兩條 pthread 在靜態陣列上經 `ipc_endpoint_open_mem` 以 `poll` 模式送收 3 筆（capacity 2），斷言 FIFO 與內容。另一個變體把 tail 的 store 改成 relaxed，預期被檢出。
**規則**：先確認 GenMC 能在本機以現有 LLVM 建置並支援所需的 C11 atomics；任何一步卡住超過一個 session 的工作量，就標 `SKIPPED` 並記錄原因。不得為了遷就工具而修改 `c/src/`。
**Gate**：正確版本通過且錯誤變體被檢出；或有原因的 `SKIPPED`。

### Phase 13 — 收尾

**建立**：`README.md`（可執行的 quick start、指令總表、§20.2 的負面保證、已知限制）、`docs/design-notes.md`（依實作寫出的 memory-ordering 論證、各語言差異、驗證覆蓋）、更新 `bench/report`。
**Gate**：全新 clone → 依 README 指令 build → `test_all.py --engine all --suite smoke` 通過。

---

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

## 17. 多 worker 拓樸（Phase 11，C only）

### 17.1 共用的多 worker controller（`experimental/common/`）

- 以原始碼方式使用 C 版 L0–L4（不修改 `c/` 下任何檔案）。
- 管理 P 個 producer 與 C 個 consumer（各 1–8）；啟動、狀態轉移、abort 流程沿用 §8，差異只有：
  - `DRAINING` 在**全部** producer 送出 DONE 後才設定。
  - 任何 worker 異常結束 → 整個 session ABORTED。
  - Worker 的 fd：3 = control；4 起為該 worker 需要的 memfd（數量由拓樸決定，以 argv 告知）。
- 統計檔：`producer<i>.json`、`consumer<i>.json`，schema 沿用 §9.7 並加 `worker_index`。

### 17.2 Fan-in：N 條 SPSC → 1 個 consumer（`experimental/fanin/`）

- N（1–8）個 producer 各自擁有一條標準 SPSC session（ABI v1，`notify = always` 或 `poll`）。Producer i 的 fd 4 是自己的 memfd；Consumer 的 fd 4 … 4+N-1 是全部 N 個 memfd。
- Consumer 迴圈：從上次的下一條開始輪詢（round-robin）各 queue 的 `try_recv`。全部回 `WOULD_BLOCK` 時：
  ```
  對每條 queue：e[i] = ne_epoch[i].load(acquire)
  重新檢查每條 queue 是否 readable；有任何一條 → 回到輪詢
  futex_waitv(waiters = {uaddr = &ne_epoch[i], val = e[i], flags = FUTEX_32}, N,
              timeout = 現在 + wait_slice（CLOCK_MONOTONIC 絕對時間）)
  回傳值是被喚醒的 index 或 EAGAIN / ETIMEDOUT / EINTR：一律回到輪詢
  ```
  `futex_waitv` 的 timeout 是**絕對時間**，與 `FUTEX_WAIT` 的相對時間不同；flags 不得帶 private。`ENOSYS` → 整個 fan-in `SKIPPED`。
- 全部 queue 都回 `END_OF_STREAM` 才結束。
- 驗證：每條 queue 各自做 §9.4 的檢查（seed = 基礎 seed + i）。

### 17.3 Fan-in Gate

```
N = 2、4、8 × 每個 producer 1,000,000 筆 × capacity 64 × always / poll：每條 queue 計數正確、verify 全 0
N = 4、capacity 2、wait_slice_ms 5000、每個 producer 200,000 筆：late_ready == 0
N = 4：其中一個 producer 在 AFTER_TAIL_PUBLISH 自殺 → session ABORTED，5 s 內全部結束
ASan preset 重跑 N = 4
```

### 17.4 Bounded MPMC（`experimental/mpmc/`）

獨立 header layout（magic `"SIPCMPM1"`；`enq_pos`、`deq_pos`、兩個 epoch 各佔獨立 cache line）、單一 memfd、所有 worker 的 fd 4 都是它。

```
cell { atomic u64 seq; u32 len; u32 producer_id; payload[max_payload] }    // stride 對齊 64
初始化：cell[i].seq = i；enq_pos = deq_pos = 0

try_enqueue:
  pos = enq_pos.load(relaxed)
  loop:
    c = &cell[pos & mask]; seq = c.seq.load(acquire)
    dif = (int64)(seq - pos)
    if dif == 0:  if enq_pos.compare_exchange_weak(pos, pos + 1, relaxed): break
    elif dif < 0: return WOULD_BLOCK
    else:         pos = enq_pos.load(relaxed)
  寫 len、producer_id、payload
  c.seq.store(pos + 1, release)

try_dequeue:
  pos = deq_pos.load(relaxed)
  loop:
    c = &cell[pos & mask]; seq = c.seq.load(acquire)
    dif = (int64)(seq - (pos + 1))
    if dif == 0:  if deq_pos.compare_exchange_weak(pos, pos + 1, relaxed): break
    elif dif < 0: return WOULD_BLOCK
    else:         pos = deq_pos.load(relaxed)
  len 只讀一次並檢查範圍；複製 payload
  c.seq.store(pos + capacity, release)
```

### 17.5 MPMC 的等待與結束

- 等待：只支援 `poll` 與 `always`（每次成功操作 bump 對應 epoch 並 `FUTEX_WAKE(1)`）；等待迴圈沿用 §7.2（無 staging）。
- Consumer 在 `DRAINING` 且 dequeue 得到 `WOULD_BLOCK` 時：重讀 state 後再試一次 dequeue，仍為空才視為 END_OF_STREAM。
- 不嘗試修復「已保留未發布」的 cell；持有它的 producer 死掉 → session ABORTED。

### 17.6 MPMC 的驗證

- Payload：`[0..8)` = 該 producer 的區域序號，`[8..16)` = producer_id，其餘為 §9.1 pattern（seed = 基礎 seed + producer_id）。
- 每個 consumer 對每個 producer 維護：收到筆數、序號總和、上一個序號（必須嚴格遞增）。
- Python 檢查：對每個 producer，所有 consumer 的筆數總和 = 送出數；序號總和 = `n(n-1)/2`；無遞減違規；無 corrupt。

### 17.7 MPMC Gate

```
1P1C、2P2C、4P4C、4P1C、1P4C × capacity 4 / 1024 × 每個 producer 1,000,000 筆 × poll / always：通過 §17.6
2P2C、capacity 2、wait_slice_ms 5000、每個 producer 500,000 筆：late_ready == 0
producer 在 CAS 成功後、seq 發布前自殺 → session ABORTED，5 s 內全部結束
ASan preset 重跑 2P2C
Benchmark X8、X9 產出
```

README 必須寫明：此 MPMC 的 try 操作不使用 lock，但單一 dequeuer 可能因某個 enqueuer 停在「已保留未發布」而無法前進，因此不宣稱 lock-free，也不宣稱 crash-safe。

---

## 18. Repository 結構

```
shm-ipc/
├── CLAUDE.md
├── PROGRESS.md
├── README.md                     # Phase 13
├── docs/
│   ├── PLAN.md                   # 本檔
│   ├── deviations.md             # 有偏離才建立
│   └── design-notes.md           # Phase 13
├── model/    check.py  README.md                 # Phase 1
├── c/        CMakeLists.txt  include/  src/  tests/  fuzz/  verify/
├── cpp/      CMakeLists.txt  include/  src/  tests/
├── rust/     Cargo.toml  Cargo.lock  src/  tests/
├── scripts/
│   ├── probe_environment.py  ipc_pattern.py
│   ├── build_all.py  test_all.py  sweep_syscalls.py  run_loom.py
│   └── bench_all.py  analyze_results.py  bench_compare.py
├── tests/    scenarios.json
├── tools/    hiccup.c                             # Phase 9
├── experimental/
│   ├── socket_baseline/                           # Phase 10
│   ├── common/  fanin/  mpmc/                     # Phase 11
├── bench/    workload.json  results/  baseline/  report/
└── reports/  environment.json  phase-<N>.json
```

`.gitignore`：`build/`、`rust/target/`、`test-out/`、`bench/results/`（`bench/baseline/` 與 `bench/report/` 進版控）。

---

## 19. 給 Claude Code 的檔案與指令

### 19.1 `CLAUDE.md` 內容（Phase 0 建立）

```markdown
# shm-ipc

權威規格：docs/PLAN.md。進度：PROGRESS.md。

## 每次開工
1. 讀 PROGRESS.md 找第一個未完成的 Phase。
2. 讀 docs/PLAN.md 的 §0、§15 該 Phase、以及該 Phase「讀」列出的章節。
3. 只做該 Phase。跑 Gate。寫 reports/phase-<N>.json。更新 PROGRESS.md。commit + tag。

## 不可違反
- 不做 storage / network / broker / kernel module / eBPF / perf PMU（PLAN §1.2）。
- C、C++、Rust 核心互不依賴。
- PLAN §2 的決策 D1–D25 不得改回。
- 所有 syscall 經過 L0 sys 模組。
- 協定檢查不用 assert()。不用 FUTEX_PRIVATE_FLAG。
- 共享記憶體的欄位一次操作只讀一次，檢查後才用。
- 進入等待前先 flush staged / deferred。
- 測試失敗先找 root cause；不靠調 sleep / timeout 過關。
- 沒跑過的測試不寫 PASS；規格做不到時寫 docs/deviations.md。
- 輸出與 log 用英文；註解與文件用台灣繁體中文。

## 常用指令
python3 scripts/build_all.py --engine all --preset release
python3 scripts/test_all.py --engine all --suite smoke
python3 model/check.py --all
```

### 19.2 啟動指令（第一次）

```
請讀 docs/PLAN.md 的 §0–§4 與 §15 的 Phase 0。
依 §19.1 建立 CLAUDE.md，建立 PROGRESS.md，然後只執行 Phase 0。
執行 Gate 指令，把實際輸出寫進 reports/phase-0.json 後回報。
缺套件時印出安裝指令並標記 BLOCKED，不要自行使用 sudo。
```

### 19.3 後續每個 Phase

```
依 CLAUDE.md 的「每次開工」流程，執行下一個尚未完成的 Phase。
開始前先列出：本 Phase 會動到的檔案、相關的 Invariant（PLAN §6.1）與陷阱（PLAN §12.2）。
完成後回報：修改的檔案、實際執行的指令與結果、Gate 狀態、已知限制。
Gate 未過不得進入下一個 Phase。
```

### 19.4 Session 切分

每個 Phase 一個 Claude Code session；Phase 6 依 6a / 6b / 6c、Phase 7 依 7a / 7b / 7c / 7d、Phase 11 依 common / fanin / mpmc 各開一個 session。換 session 不需要重貼規格。

---

## 20. 完成定義

### 20.1 主線完成（Phase 0–9）

- Model 的結論與 §16.4 一致。
- 三語言各自可 build / run / 正常結束 / abort 清理，互不依賴。
- 三語言的 U1–U17 與 T001–T036 全部 PASS（`large` 允許有原因的 SKIPPED）。
- C / C++ 的 scenario、crash、corrupt 在 ASan + UBSan 下通過；U14 在 TSan 下無報告。
- Rust 的 LM1–LM4 通過、LM5–LM6 如預期失敗（或有原因的 SKIPPED）。
- T040 互通全過。
- Benchmark 報告含 §14.2 全部組別、X1–X4、工程成本表、驗證覆蓋表。

### 20.2 README 必須寫明的負面保證

- Crash 後不保證任何訊息交付，不提供 exactly-once，不修復舊 session。
- 只支援 x86-64 Linux；跨語言互通只在本機驗證。
- 對不可信對端的保證範圍如 §6.5；不保證惡意對端下的 liveness。
- Model 與 loom 的結論只涵蓋它們實際窮舉的小參數與所模擬的記憶體模型；C / C++ 的 memory ordering 除了選配的 GenMC 外，沒有工具層級的弱序驗證。
- `ALWAYS` 模式每次發布含一次 `futex_wake` syscall；只有 `POLL` 模式的 try 路徑是純 user space。阻塞 API 不是 lock-free。
- WSL2 上的數字只適用於同一環境內的相對比較。

### 20.3 進階項目的處置

| 項目 | Phase | 未通過時 |
|---|---|---|
| PACKED_HOT、cached peer index、socket baseline | 10 | 移除該 hook 或保留為已知失敗，主線不變 |
| Fan-in、MPMC | 11 | 留在 `experimental/`，標示未通過 |
| GenMC | 12 | `SKIPPED` 並記錄原因 |
