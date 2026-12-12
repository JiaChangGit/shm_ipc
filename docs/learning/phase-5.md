# Phase 5：把測試結果變成能重跑、能追查的證據

Phase 4 已經有可以正常啟動、排空與回收的 C 程序。這一階段要處理另一個問題：當案例變成幾百組，如何確定沒有漏跑、沒有把錯誤的退出碼當成功，也沒有在測試逾時後留下 worker？

本篇從 harness 的一次執行追到判定，再說明 syscall 注入、資源取樣與記憶體影像 fuzz。完成狀態以 [PROGRESS.md](../../PROGRESS.md) 與 [Phase 5 報告](../../reports/phase-5.json) 為準。文件中的推演是解釋判斷分支；實際執行數量、耗時和未驗證範圍，要回到該次報告，不能由測試檔已存在推論全部通過。

## 先看一次測試要經過哪些層

[scenarios.json](../../tests/scenarios.json) 列出各案例的參數、預期結果和額外檢查。[test_all.py](../../scripts/test_all.py) 決定要跑哪些案例；[ipc_test_support.py](../../scripts/ipc_test_support.py) 負責啟動程序、保存輸出、發送測試訊號、取樣以及共同檢核。真正傳訊息的程式仍是前一階段的 `ipc-c`，測試不另寫一條簡化資料路徑。

```mermaid
flowchart TD
    C[scenarios.json<br/>輸入與預期條件] --> S[test_all.py<br/>選取、去重與排程]
    S --> E[execute_case<br/>建立獨立 process group]
    E --> R[ipc-c run<br/>Controller 與兩個 worker]
    R --> F[stdout、stderr<br/>controller 與 worker JSON]
    E --> O[訊號事件與資源取樣]
    F --> V[共同檢核與案例額外條件]
    O --> V
    V --> P[case.json 與整批 report.json]
```

圖中的 harness 不參與 ring 的發布、釋放或 futex 握手。它可以延遲 workload、殺掉程序，也可以觀察結果；但它不能替 engine 補發 wake，或在失敗後偷偷改參數重試。

在專案根目錄的 WSL/Linux 執行：

```bash
python3 -B scripts/build_all.py --engine c --preset release,asan,tsan,fuzz
python3 -B scripts/test_all.py --engine c --suite smoke --list
python3 -B scripts/test_all.py --engine c --suite smoke
```

`--list` 只列出案例，沒有啟動 engine。普通執行會逐案印出 `RUN` 與結果，最後給出整批報告的路徑。未指定 `--output-dir` 時，工具使用含執行時間的目錄，避免覆蓋上一批證據；自行指定的目錄必須是新的或空的。

Windows 宿主使用同一個 launcher，例如：

```powershell
python scripts/dev.py python3 -B scripts/test_all.py --engine c --suite smoke
```

`build_all.py` 的 `--engine all` 保留舊版三 engine 語義；Phase 5 執行時 C++ 與 Rust 尚未完成，所以當時的 Gate 明確使用 `--engine c`。目前主線 Gate 使用 `--engine c` 或 `--engine cpp`；Rust 未實作時，`all` 仍會因缺少選配 engine 回報 BLOCKED。

## 從 T009 的參數追到判定

先挑一個會區分 lost wakeup 與普通傳輸成功的案例：

```bash
python3 -B scripts/test_all.py --engine c --suite scenario --case 'T009*'
```

這是局部重跑，用來觀察問題；報告會保留 `complete_coverage=false`，不能取代完整 scenario Gate。T009 的主要輸入是：

```text
--messages 10
--wait-slice-ms 5000
--hook consumer_pre_wait_sleep_ms=300
--hook producer_start_delay_ms=100
```

依 [PLAN §13.5](../PLAN.md)，Consumer 先來到等待前的 hook，Producer 延後開始。測試刻意放大「重新檢查佇列之後、真正呼叫 futex 之前」的空窗。

可能的時序如下，這是推演，不指定某次執行一定採用同樣排程：

1. Consumer 發現沒有資料，登記 waiter、讀取 epoch，重新檢查後仍是空的。
2. Consumer 在 PRE_WAIT hook 延遲。此時它還沒有睡進 kernel。
3. Producer 發布資料並改變 epoch；最後的生命週期轉移也可能再次增加 epoch。
4. Consumer 呼叫 futex 時帶的是先前保存的 epoch。kernel 發現值已不同，回傳 EAGAIN。
5. Consumer 重新檢查佇列，取得資料，最後依 DRAINING 與 tail 判斷 EOS。

如果工具只檢查 exit 0，這個案例就失去區分能力。harness 還要核對 Consumer 的 `futex_eagain >= 1`、兩端 `late_ready == 0`，以及總耗時小於兩秒。`--wait-slice-ms 5000` 是要求的上限；真正的 worker 有 control fd，等待層會把單次切片限制在 50 ms 內，以便檢查 Controller 是否消失。因此本案例不能被描述成「實際睡了五秒」；EAGAIN 與 late_ready 計數才是區分 epoch 競爭、正常喚醒與切片補救的依據。沒有 control fd、實際使用五秒切片的跨程序核心測試是 U15，詳見 Phase 3 報告。

等待細節仍在 [Phase 3](phase-3.md)。這一階段增加的是對外測試與證據鏈，沒有換掉已驗證的等待演算法。

## exit 0 為什麼還不夠

`validate_clean` 會把程序的退出結果和各份統計放在一起看。對每個正常 session，至少要成立：

```text
producer.count == consumer.count
producer.bytes == consumer.bytes
head_final - initial_position == count
tail_final - initial_position == count
verify.gaps == verify.dups == verify.corrupt == verify.len_errors == 0
```

還要確認兩個 worker 確實以 exit 0 結束、沒有存活的程序，Controller 的 fd 數回到起點。若有指定訊息數，不能只接受兩端「一樣少」；例如原本要求 100000 筆，兩端都只做 99999 筆，仍必須失敗。

這些欄位各自排除不同問題。兩端 count 相等，不能排除兩端一起少處理資料；head／tail 相等，也不能排除 payload 被破壞；verify 全零，則不能證明 Controller 已經回收程序。它們必須共同成立。

JSON 解析成功也不是驗證完成。缺少欄位、欄位型別錯誤、重複 session index，或 histogram bucket 不合法，都不能因為 Python 容易把資料轉成字典而被忽略。測試工具本身也需要反例，才能避免把輸出損壞當成 engine 通過。

## timeout 之後由誰清理

每個 `run` 都放在獨立的 process group。外層 timeout 是測試工具的保護邊界；逾時時，harness 記錄 FAIL，再對該 process group 發出 SIGKILL，避免只殺 Controller 卻留下別的程序。

這與 engine 自己的 `--op-timeout-ms` 不同。操作 deadline 到期是正常 Status 路徑，worker 記錄之後可以重試；外層 timeout 則表示整個案例未在規定時間內完成，不能因清理成功就改判 PASS。

Controller 被故障注入殺掉時，harness 會先觀察 worker 是否在期限內消失，再做失敗後的保險清理。`process_presence` 必須保留清理前的觀察。如果先殺掉殘留程序，之後才記「沒有存活 worker」，就會把真正的生命週期缺陷藏起來。

`live.json` 以暫存檔再 rename 更新，適合取得當前三個 pid；多 session 的完整 worker 名單則要讀 `controller.json`。Controller 在寫 live.json 之前就被殺掉時，沒有這個檔案是合理結果，仍要留意該次 process group 的殘留成員。

## 整批中斷與單例失敗分開處理

第一次完整 Release 批次在外層工具的 3600 秒上限被中斷，當時已有 197 個案例
完成且通過，最後兩個 chaos 案例尚未留下完整驗收紀錄。這次工具退出碼仍是 124，
沒有改寫成成功；也沒有修改單例 timeout、seed、注入頻率或通過條件。

續跑依 [D005](../deviations.md#d005整批工具中斷後的測試續跑) 同時提供舊資料目錄、
原始來源 fingerprint 與保存的原 harness 原始碼。`load_resume_context` 會確認
engine、共用檢核和案例設定未變，原有判定函式的 AST 也相同，再逐案比對命令、
原始 result.json 與檢核結果。FAIL 不能自動重試；缺少完整紀錄的案例建立新 session。
此功能採保守的同一 checkout 比對，並非可跨來源版本任意沿用的測試快取。

最後的完整 Release 報告分列 197 個沿用案例與 2 個新執行案例；沿用的紀錄也須
重驗通過。console 的 RUN／PASS 是逐案處理進度，不能直接當作本次新啟動程序的
次數，應查看報告的 `resume.reused_cases` 與 `resume.newly_executed_cases`。
原中斷資料與續跑結果都會保留，不能只發布後者而隱藏前者。

## 訊號測試要驗證 deadline，而非只確認沒有 crash

T010 讓 Producer 延後三秒開始，Consumer 的操作 timeout 為一秒。harness 在觀察到 live.json 後等待 500 ms，再依指定時程對 Consumer 發送 SIGUSR1，持續兩秒。

500 ms 是案例的前置安排，用來避免 worker 尚未安裝 handler 就先收到訊號。它不是在失敗後增加的等待，也不改動原本的一秒 deadline。

工具會保留實際發送次數與起訖時間，並要求 Consumer 至少出現一次操作逾時，第一次 timeout 的耗時落在 1000–1300 ms。若每次 EINTR 都重新開始一秒，訊號越密集就越難逾時，這個數字會揭露問題。相反地，程式只是沒有被 SIGUSR1 殺掉，不能證明 deadline 保持正確。

T025 則對 Controller 發出 SIGINT，檢查 reason 5 的 abort 與 worker 回收。兩者使用不同的訊號、目標和判定，不能互相代替。

## Syscall 掃描如何決定注入位置

[sweep_syscalls.py](../../scripts/sweep_syscalls.py) 先以 capacity 4、payload 64、200 筆訊息跑正常 baseline，再讀取三個程序各自的 `sys_calls` 快照。ALWAYS 與 COND 分別建立 baseline，不把一種模式的計數套到另一種。

假設某個 role 的 baseline 是 K=217，工具就會依序測 1 到 222。若 K 超過 600，則保留前 300 點，再從 301 到 K+5 的範圍等距取 300 點，包含最後的 K+5。這樣能限制執行量，同時保留最早的建立、設定與 attach 路徑。

注入發生在第 N 個 L0 包裝函式準備發出 syscall 之前。它不能覆蓋任意 C 指令、任意 allocator 內部路徑，或 stdio 隱含的全部 kernel 呼叫；`sys_calls` 也不是 strace 的總數。這個邊界延續 [Phase 4 的計數說明](phase-4.md)。

```mermaid
flowchart TD
    B[正常 baseline<br/>取各 role 的 K] --> T[產生 N 清單<br/>到 K+5 或規定的取樣]
    T --> I[新 session<br/>role:N 注入]
    I --> X{實際退出結果}
    X -->|0| C[完整核對乾淨結束]
    X -->|2| A[核對 ABORTED、耗時與程序回收]
    X -->|Controller SIGKILL| P[核對 worker 在期限內消失]
    X -->|其他或逾時| F[FAIL 並保留重跑命令]
```

為什麼指定 N，卻允許 exit 0？因為 futex、poll、wake 和操作重試的次數會隨排程改變。某次正常 baseline 到過第 217 點，不代表下一次一定也到這裡。只要注入尚未到達，完整正常完成就是合法結果；但仍必須核對全部計數與資源，不接受「沒有 crash，所以算過」。

另一個常見錯誤是把 worker 的 exit 3／4 也當成預期故障。規格允許的是 session abort 或 Controller 被指定訊號殺掉；驗證錯誤、系統錯誤與殘留程序都要視為失敗並查原因。

局部除錯可以限制 notify、role 或 target；這只驗證選定點。完整 sweep Gate 要使用預設的兩種模式和三個 role，並在報告中留下實際 K 與完整 target 清單。

## Stress、large 與 soak 分別在問什麼

| 類型 | 主要問題 | 不能因此推論的事情 |
|---|---|---|
| 大量固定 workload | 游標跨界、batch、payload 組合與等待是否持續一致 | 沒有執行過的參數也正確 |
| 50 個 chaos seeds × 兩種通知模式 | 同一套 hook 下，更多交錯安排能否完成 | seed 能重現 OS 排程，或已窮舉所有時序 |
| Large mapping | 最大容量與 payload 的資源使用是否可行 | 小記憶體環境也必定能配置 |
| 五分鐘 soak | 長時間執行是否累積 fd 或記憶體用量 | 沒有任何形式的記憶體洩漏 |

T035 不會只挑幾個 seed 跑到成功為止。每個指定 seed 都是獨立案例；奇數 seed 另開 batch 4，ALWAYS 與 COND 都要覆蓋。每次 harness 內的案例循序執行，只有 T015 刻意同時啟動兩個 run；安排多批測試時，也要把這個內部並行量算進兩個 session 的資源限制。

T033 在執行前檢查可用記憶體。若不足以容納指定 mapping 與保留空間，報告會留下 SKIPPED 與實際資源證據；這與執行後 PASS 不同。一般 scenario 失敗不能藉這個機制略過。

T034 執行 300 秒，每十秒取樣兩個 worker 的 fd 數與 PSS。fd 應維持固定；PSS 是按共享比例分攤的實體頁用量，不是 malloc bytes 或 RSS 的別名。harness 要求每端至少 20 筆樣本；後半段若每筆都不下降，而且末筆高於首筆，就判為持續成長並失敗。完整序列仍會保留，方便分辨短暫配置、頁面比例變化與持續累積。

這裡的判定是有限時間的觀察。如果 PSS 出現異常，應先看取樣時刻、worker 狀態與實際配置路徑，再決定是否需要修正；不能單純放寬閾值，或縮短 soak 讓結果變綠。

## Fuzz 的輸入為什麼從有效影像開始

任意 bytes 通常會在 magic、ABI 或大小檢查就被拒絕。如果只餵完全隨機的 header，很多執行時間都花在最外層，較難走到 slot 與游標檢查。

[fuzz_attach_recv.c](../../c/fuzz/fuzz_attach_recv.c) 因此先建立有效的 capacity 8、payload 64 影像，再覆蓋輸入。初始 corpus 直接使用 U13 共用的影像建構與變異 helper，不另外維護一份看似相同的 ABI 初始化。

輸入的前四 bytes 決定操作時的 lifecycle，第五個 byte 決定在 attach 前或後覆蓋影像，之後最多 5120 bytes 是實際 overlay。後者可區分兩種保護：attach 前的不合法 header 應被拒絕；attach 後，即使共享 header 被改寫，endpoint 仍須使用自己的已驗證組態，不能再次信任被改過的 stride 或 capacity。

每筆輸入最多對 Consumer 呼叫 32 次 `try_recv`，對 Producer 呼叫 32 次 `try_send`，不進入阻塞等待。target 檢查合法 Status、回傳長度及私有 buffer 前後的 canary；ASan／UBSan 另外檢查記憶體與未定義行為。無效輸入得到 PROTOCOL_ERROR 或 ABI_MISMATCH 是正常拒絕，不是 fuzzer 找到的 crash。

建置與輸入格式的完整說明見 [c/fuzz/README.md](../../c/fuzz/README.md)。libFuzzer 的 flags 已依 [LLVM 官方文件](https://llvm.org/docs/LibFuzzer.html) 核對。core 使用 `fuzzer-no-link` 做 coverage instrumentation，只有 driver 在連結時加入 libFuzzer 的 main，避免和既有執行檔的 main 衝突。

本次 fuzz Gate 的完整命令、初始 corpus 雜湊與結果在 [fuzz summary](../../reports/phase-5/fuzz/run-1/summary.json)。原始 72 個種子與可變動的工作 corpus 分開保留，才能說清楚哪些 bytes 是最初的 U13 輸入，哪些是執行期間新產生的輸入。

120 秒沒有找到問題，只能支持這批實際輸入與路徑的結果。它沒有驗證跨程序排程，也沒有證明所有惡意共享記憶體都安全。模型、sanitizer、scenario、crash、soak 與 fuzz 各自回答不同問題，不能拿單一數字取代其他證據。

## 面試時如何說明這套驗證

可以先選一個具體保證，再交代它的反例與檢查方式。例如：「Producer 在 tail 發布後、wake 之前死掉時，Controller 必須 abort 並喚醒 Consumer；專案以這個位置的注入檢查 reason、退出時間與程序回收。」接著補上 crash 後沒有交付保證，而不是把它描述成 exactly-once。

另一個有用的切入點是工具可信度：正常退出、JSON 已產生、全部條件通過，是三個不同階段。能解釋為什麼 fake engine 的 exit 0 仍可能被 harness 判 FAIL，通常比只背出測試數量更能展現工程判斷。

規格凍結也只是行為基準的版本標記。只有 Phase 5 的 Gate 達到規定結果並留下報告，才建立 `spec-freeze-v1`；之後語言實作應遵循相同行為，規格修正則依 deviations 流程處理。標記本身沒有取代測試。

## 練習與可核對的答案

**練習一：** 要求 100000 筆，兩份 worker JSON 都回報 99999，verify 全零，Controller 正常退出。能通過嗎？

不能。兩端一致只證明它們對同一個錯誤總量達成一致；harness 還要和案例要求比較，並核對最終 head／tail。可讀 `validate_clean` 與案例的 `messages` 欄位。

**練習二：** syscall 注入的 N 超過這次實際計數，程式 exit 0。是否表示注入失敗，所以測試失敗？

不一定。排程會影響 L0 次數；這是規格允許的分支。仍須通過完整乾淨結束檢查。只看 exit 0 就接受，或強迫每一點都被殺掉，兩者都不對。

**練習三：** 外層 timeout 後，harness 成功殺掉 process group，最後沒有任何殘留程序。結果應該怎麼記？

FAIL，另記錄清理結果。清理是避免污染後續實驗，不能把未完成的傳輸改成成功。

**練習四：** 把 50 個 chaos seeds 改成只跑 seed 1，命令 exit 0，是否完成 stress Gate？

沒有。這是局部測試，可以協助除錯，但報告必須保留選取範圍。完整 Gate 需要規格指定的 seed、模式與其他 stress 組合。

**練習五：** fuzzer 在 120 秒內走過很多輸入，是否能宣稱 lost wakeup 已被證明不存在？

不能。這個 target 使用單程序私有影像，只執行非阻塞操作。lost wakeup 要回到等待模型與跨程序等待案例；fuzz 的貢獻是檢查輸入與記憶體邊界。

**練習六：** PSS 後半段逐步增加，改成只比較最後一次與起點就通過了。這樣足夠嗎？

不夠。應保留原取樣序列，查明增加來自哪個資源與生命週期。改判斷方式必須有原因，不能只因新的方式讓失敗消失。
