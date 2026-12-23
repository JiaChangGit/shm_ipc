# 規格修正紀錄

## D001：latency 模式需要在複製前後取樣

2026-11-14，Phase 4。PLAN §9.3 要求 `copy + batch 1` 直接呼叫
`send_until / recv_until`；但 §9.6 要求 Producer 在 stage 前取 timestamp，
Consumer 在 peek 成功後、複製前取 timestamp。既有 until API 把這些動作包在
函式內，呼叫端無法放入取樣點。

最小修正：只有 `--latency` 啟用時，worker 明確呼叫 claim / stage / flush 與
peek / defer / flush，並在指定位置取時鐘。`--api copy` 仍使用私有 buffer
與 slot 之間的複製；非 latency 的 `copy + batch 1` 照常使用 until API。
不修改共享 ABI、queue 演算法、阻塞協定與統計欄位。後續語言依此行為實作。

## D002：STOPPED 後仍須驗證退出結果

2026-11-14，Phase 4。PLAN §8.1 稱終止狀態不能再轉移，但 §8.4 要求設
STOPPED 後才等 EOF 與 wait4，並明定任何非零或 signal 結束仍須 abort。
因此 STOPPED 在退出驗證完成前只代表資料面停止，允許因退出失敗轉成
ABORTED。驗證完成後才把 session 寫為 OK；不允許重新進入 RUNNING。

## D003：batch 的 crash 計數在發布邊界判斷

2026-11-14，Phase 4。PLAN §13.3 的「訊息計數達到 N」在 batch 模式可能
跨過 N，例如 batch 8 在一次發布時由 496 到 504。發布與釋放點以該批涵蓋的
最後一筆為計數，首次達到或超過 N 即注入，避免指定 500 卻永不觸發。
BEFORE_SLOT_WRITE / BEFORE_SLOT_READ 仍逐筆判斷；BEFORE_WAIT 另計即將呼叫
futex_wait 的次數。Controller 的 N 仍是到達指定點後的毫秒數。

## D004：收到 START 時狀態可能已向前推進

2026-11-14，Phase 4。PLAN §8.2 要求 worker 收到 START 後檢查 RUNNING。
但兩個 worker 的排程沒有先後保證：只送一筆時，Producer 可能先完成，
Controller 已設 DRAINING，Consumer 才讀到原先送出的 START。極短的 duration
也可能在 worker 被排程前進入 STOPPING。嚴格要求相等會把正常執行判成失敗。

最小修正：完整且合法的 START 之後，Producer 接受 RUNNING / STOPPING，
Consumer 接受 RUNNING / STOPPING / DRAINING，接著依既有 queue 狀態規則操作。
ABORTED 對應退出碼 2；INIT / READY / STOPPED 仍拒絕。不增加訊息種類或狀態 writer。

## D005：整批工具中斷後的測試續跑

2026-11-14，Phase 5。第一次 Release Gate 的外層工具設定了 3600 秒整批上限，
在 197 個案例已完成、chaos 第 99 組執行中時中斷。已完成案例均為 PASS；
最後兩個案例沒有完整 harness 驗收結果。中斷後確認 Controller 與 worker 均已退出。
這是整批工具預算不足，不能把它寫成原命令成功，也不能改動單例的 timeout 或注入條件。

最小修正：harness 支援明確的續跑來源。沿用前一批 PASS 前，必須比對原始來源
fingerprint、完整案例目錄及參數，確認 C engine、共用檢核、案例設定均未改動，
並逐項重驗舊紀錄。新增續跑功能之外，原有判定函式須與保存的原始碼 AST 相同。
已記錄 FAIL 的案例拒絕沿用或自動重試；缺少完整紀錄的案例重新建立 session 執行。
新報告分別列出沿用與新執行的案例，只有完整案例集合全部驗證成功才可 PASS。

原中斷命令、退出碼 124、來源與輸出全部保留。資料面、單例時限、workload、seed
與通過條件不變；這項調整只處理驗證工具的中斷與證據接續。

## D006：atomic_ref 的適用欄位

2026-11-14，Phase 6。§11.2 的「所有存取經 atomic_ref」若涵蓋整個 mapping，
會與 §5.2「Slot 欄位不是 atomic」衝突，也未區分 attach 時快取的不可變組態。

§11.2 改為明確指共享同步欄位：state、abort_reason、bench_phase、head、tail、
epoch、waiters 與 attached 皆透過 atomic_ref 存取。不可變 header 欄位一次讀入
區域值並驗證；slot metadata 保留普通寫入與單次讀取，可見性依原 release／acquire
協定。只釐清 C++ 的表達方式，§5–§10 的 ABI、演算法與三語言行為不變。

## D007：soak 取樣不跨越執行截止

2026-11-15，Phase 6。T034 第一次執行的傳輸與排空正常，但 harness 在第 300 秒
取樣已退出的 worker，讀取 `smaps_rollup` 得到 ESRCH。Controller 當時仍在寫報告，
所以只看 Controller 是否存活，不能保證 worker 還可被取樣。該批仍保留 FAIL；
當次 10–290 秒各有 29 份樣本、worker exit 0、計數相同與無殘留的紀錄均保存。

最小修正：T034 的每十秒取樣只在 workload 截止前進行，不要求第 300 秒邊界上
已退出的 worker 仍可讀取。以 harness 啟動時刻加 CLI 的 warmup 與 duration 作為
保守截止；其後的正常排空仍由原本的 exit、統計、計數、fd 與程序回收檢查驗收。
截止前的取樣錯誤仍為 FAIL，不事後豁免 ESRCH、不縮短 300 秒 workload，也不修改
PSS、fd、最少樣本數或 timeout 判定。加入固定時鐘的截止前／等於截止／截止後測試，
再重新執行完整 Gate。原始失敗與主動中斷的 Release 輸出留在
`reports/phase-6/pre-soak-fix/`，不當作通過證據。

## D008：主線聚焦 C／C++，收斂後續範圍

2026-11-15，Phase 6 完成後的規劃檢查。使用者確認以 C／C++ 的 Linux 系統軟體與
韌體為主，Rust 改為選配。Phase 0–6 的實作、報告、commit 與 tag 保留；
後續重編為 Phase 7 兩語言互通、Phase 8 聚焦量測、Phase 9 展示與重建驗收。

尚未實作的 Rust／loom、PACKED_HOT、cached peer index、socket baseline、多 worker
拓樸與 GenMC 不再是主線完成條件。這是範圍與效益取捨，不宣稱它們技術上無法實作。
原規劃另有 `--hook` 一律禁止用於 benchmark、效能實驗卻依賴 hook 的衝突；fan-in
的獨立 magic、SPSC ABI 與可共用層級也有不同敘述。撤回這些未實作的要求，不另加
一套實驗架構來解決它們。D20、D22、D23 的編號保留作歷史識別，主線不再要求實作。

主線環境與完成 Gate 僅要求 C／C++；Rust／Cargo 不得阻擋兩語言的環境檢查。
`--engine all` 的既有三語言語義不變，主線命令改為明列 `c` 與 `cpp`，避免為規劃
收斂而修改受驗證的 harness。互通矩陣為四種有序語言組合、四個情境及兩種通知模式，
共 32 個案例。量測限兩語言與少數預先固定的對照，不再要求全套進階實驗與統計回歸工具。

只維護 `docs/PLAN.md` 這份權威規格。原始 v3 Markdown 與 HTML 保留為來源，不預設
載入，也不複製另一份大型選配規格。既有 ABI v1、資料路徑、故障注入與歷史失敗證據不刪除。

## D009：50 ms 是等待請求上限，不是排程保證

2026-11-15，後續規劃檢查。原 I10 與 §12.2 要求任何等待在 50 ms 內檢查 state
與 control fd；user-space 無法保證 OS 或虛擬機何時重新排程。這也與 U15 刻意
不帶 control fd、使用 5000 ms futex 切片的測試目的衝突。

最小修正：有 control fd 時，futex 的請求切片上限是 50 ms，再受原始絕對 deadline
限制；執行緒取得 CPU 後依原等待迴圈重檢 state、predicate 與控制事件。沒有 control fd
的核心測試可使用 5000 ms 切片。這只釐清現有 C／C++ 行為，不改等待演算法、deadline、
測試參數或 `late_ready == 0` 的驗收條件。

U15 才是無 control fd 的長切片觀察；T032／T035 的 worker 仍帶控制監看，不能把 CLI
的 5000 ms 當成每次實際 futex 請求長度。`late_ready` 表示切片逾時後 predicate 已就緒，
本身不能證明某次 lost wakeup，也不能把系統停頓一律歸因於 queue；Phase 6 的失敗與環境
觀察仍以原報告的範圍保存。

## D010：互通另查兩端的 engine 與喚醒方式

2026-12-12，Phase 7 實作時。T040 原本只沿用原案例的判定。這些判定有兩個看不到的地方：

1. 它們不看 worker 是哪個 engine。C Controller 若兩端都啟動 C，所有條件照樣通過。
2. 它們不看等待是怎麼結束的。在 C++ 的副本中對調 `not_empty_epoch` 與 `not_full_epoch`
   （結構與編譯期檢查一起改，模擬看錯規格），C++ 的 22 個原生測試與 37 個 smoke／scenario
   案例全部通過；16 個跨語言案例那一次也有 12 個通過。通知送到沒有人等的 futex，是 50 ms 的
   切片讓傳輸繼續：T003 由 0.08 秒變成數秒，有時超過 30 秒的外層期限；沒超過時，沒有一條判定會看。只對調兩個 waiters 時，
   8 個跨語言 COND 案例有 6 個通過。T017 會失敗，是因為慢到外層期限，不是判定認得這個錯誤。

最小修正：只在 T040 加兩條判定，原案例與 engine 都不改。

- 統計檔的 `engine`、Controller 的 `engine` 與記錄的執行檔路徑，都要是指定的那一個。
  被 SIGKILL 的 worker 沒有統計檔，只看路徑。
- 每個留有統計檔的 worker，`slice_timeouts` 超過 1 次，而且超過 `futex_waits` 的一半時，判失敗。

第二條不要求 `slice_timeouts == 0`，理由同 D009：一次逾時可能只是系統停頓。加上之後，上面兩種
對調在該受影響的跨語言案例全部失敗（16／16 與 8／8），未改的版本 32 案全部通過，
當時兩端的 `slice_timeouts` 都是 0。另一種對調（slot 的 `length` 與保留欄位）不需要新判定，
16 個跨語言案例原本就全部失敗，而 C++ 單獨測試仍全部通過。

T040 的 T021 只取一個注入點。原始 v3 規格寫明是 `consumer:BEFORE_HEAD_RELEASE:1000`，
收斂規格時漏了這個條件，現在補回。

## D011：個人筆記不放進 repo

2026-12-13，Phase 9。規格原本要求一份個人筆記。它不是專案文件，
所以由使用者留在本機。可重跑的展示由 README 的「自己跑一次」與各 Phase
帶讀提供，設計取捨與常見問題寫在設計說明與帶讀。Gate 的其他條件不變。

## D012：編譯器把接上時的欄位讀了兩次

2026-12-23，為「對方邊寫邊改」寫實驗時發現。這是程式的錯誤，不是規格的：D7 與 §6.5
要求共享欄位在一次操作中只讀一次，`c/src/layout.c` 的 `ipc_layout_validate` 也照著寫，
註解也這樣說，但指標沒有 `volatile`。GCC 15.2 在 `-O2`、`-O3` 把 `capacity` 與
`max_payload` 各讀兩次，檢查第一次的值，把第二次的值存進 endpoint 的私有設定。

- 條件：對端已經有可寫的 mapping，而且在另一個 worker 接上的那幾道指令之間改寫 header。
- 後果：私有的 `capacity` 可能是沒檢查過的值，slot 位址因此算到 mapping 外面。
- 範圍：只有 C 版的接上檢查。C 版的資料路徑（`ipc_recv_peek`）本來就用 `volatile`，
  C++ 版全部用 `atomic_ref`；C++ 以同樣方式試了約 1.4 億次接上，沒有發生。
- 為什麼沒有早點發現：U10、U13 與 fuzz 都在接上之前或之後竄改，不是同時；
  ASan 與 TSan 的建置用 `-O1`，那時只讀一次。

最小修正：指標改成 `const volatile`，兩個 byte 陣列改用迴圈複製。ABI、協定、狀態碼與 C++ 版
都沒有改。修正後，每個欄位在 Release 執行檔裡各只有一道讀取指令。

新增單元測試 `double_fetch`（[說明](learning/double-fetch.md)）：放回修正前的 `layout.c` 會判 FAIL。測試一開始只改 `capacity`，同樣被讀兩次的 `max_payload` 沒有測到；同一天補上，只有 `max_payload` 多讀一次時也會判 FAIL。
對照組在任一個欄位抓不到改寫，或可用的處理器核心少於兩個時，結果是 SKIPPED，不算通過。

重跑的驗收（2026-12-23，同一台機器，命令同 [SCRIPTS.md](../SCRIPTS.md)）：

| 項目 | 結果 |
|---|---|
| C 單元測試：release、asan、tsan | 各 23 項通過 |
| C smoke、scenario、crash、stress | 199 案通過 |
| C scenario、crash（ASan） | 83 案通過 |
| C 與 C++ 互通 | 32 案通過 |
| ASan 竄改 20 萬輪、fuzz 120 秒 | 通過；fuzz 執行約 1,461 萬次，沒有留下失敗樣本 |
| 系統呼叫逐點注入、100 萬筆大量傳輸、300 秒 soak | 通過 |

沒有重跑的：C++ 自己的 Gate（C++ 原始碼沒有改）與 Phase 8 的效能量測（接上檢查不在量測的區間）。
