# ai-general-framework 改進建議

> 交給 Claude Code 在 ai-general-framework repo 使用。本文件是根據 shm_ipc 的 C／C++ Linux 系統專案經驗所寫；框架原始碼在本次工作中只讀。

## 給 Claude Code 的執行指示

先讀目標 repo 的 AGENTS.md、docs/maintenance.md 與本報告提到的現有檔案。先檢查 git status 和完整 diff；保留使用者已修改的內容，不覆蓋、不回復、不清理未提交變更。逐項確認建議是否已實作，只補缺口。修改範圍限 ai-general-framework；不要把 shm_ipc 的 Linux IPC 規格、專案 Phase、測試矩陣或專案敘事加進通用核心。沒有證據的效果不寫成已改善，也不宣稱省下 token。

## 使用情境與證據限制

shm_ipc 是 x86-64 Linux user space 的 C11／C++20 系統程式專案。開發涵蓋資源生命週期、共享原子欄位、futex 等待、fork/exec、crash 清理、故障注入、長時間測試與跨 session 接手。實作經驗整理在 shm_ipc 的 docs/framework/observations.json，編號 F001–F024。

框架已有可重用基礎：有限輸出的 context search/extract、shell-free argv 執行、原始 stdout/stderr 擷取、明確的 capture_complete 結果、證據雜湊與 task handoff、按需 skills/reference、維護與行為評估文件。下列建議不是要求重做這些功能；Claude Code 應先查現有工作樹與未提交 diff。

本次沒有固定宿主／模型／任務的前後 token 對照，也沒有真人學習成效測量；Claude Code 與 OpenCode 在本機的實際 skill 載入未驗證。報告只支持下列工程情境中的問題與改進方向，不支持普遍成功率或成本改善比例。

## 優先建議

### 1. 讓診斷證據對準實際對象、事件與時間窗

**經驗：** 有工具回報 PASS，不代表它觀察到目標程序的相同位址、同一個 fd／process 或有效期間。共享 mapping 的不同虛擬位址會影響 ThreadSanitizer 對存取關係的觀察；supervisor 尚存活也不代表 worker 還能從 procfs 取樣；readable event 也不能直接推成對端 EOF。相關案例：F012、F015、F016、F022、F023。

**建議：** 在既有 debug-root-cause 或 review-change 指引加入精簡檢查：指出被觀察的對象與識別方式、觀察時段、工具實際回報的事件，以及這份證據不能支持的結論。只有在現有指引缺少時才補一小段；不要建立新的通用除錯 skill。

**驗收：** 在既有 evals 加入至少一個正反例：診斷工具回傳成功，但觀察對象或時間窗不匹配。答案必須指出範圍限制，不能把工具 exit 0 寫成系統性質已證明。沿用既有 eval runner，不新增依賴。

### 2. 對驗證器本身測試「不完整卻成功」的反例

**經驗：** IPC 專案的模型 CLI、harness 與報告檢查曾遇到缺預期結果、缺統計欄位、局部案例集合、外層命令中斷或程序殘留等 false-success 邊界。修正後用小型 fixture 測試缺資料、錯格式、部分覆蓋及殘留程序。相關案例：F008、F018–F021、F024。

**建議：** 在現有 review/debug/eval 方法中，要求對「測試工具、checker、harness」審查其拒絕條件：空／缺欄位、部分結果、命令未啟動、命令已執行但 capture 不完整、非零退出、timeout 與殘留程序。讓工具退出碼、測試驗收狀態與證據保存狀態分開表達。AGF 的 run helper 已有 result/capture 欄位；先核對目前程式碼與測試，避免再造一套 envelope。

**驗收：** 使用合成資料建立短小回歸案例：有 PASS 資料、缺必要資料、部分覆蓋、工具中斷各一種。缺資料或中斷不得被彙整為 PASS；確實執行的 FAIL 不可由自動 retry 隱藏。

### 3. 把 host bridge 視為另一個命令解析邊界

**經驗：** subprocess 使用 argv list 與 shell=False，仍不能保證下一層 WSL／遠端 bridge 不會把 glob、引號或 command substitution 當語法。另一個常見問題是 PATH 找不到工具，被誤判成工具不存在；包裝器選對來源檔案，也不表示子命令收到相同 --source。相關案例：F001、F002、F005、F007。

**建議：** 查現有工具與 adapter 指引、launcher 測試。缺少時補少量跨平台 conformance case：含空格與 shell 中繼字元的 literal arguments、子程序 exit code 傳遞、PATH 與明確路徑發現區分、wrapper 轉傳來源參數。測試應針對實際支援的 adapter，不新增只給 WSL 的通用 helper。

**驗收：** 正反測試能確認字元逐一保留、退出碼不被吞掉、來源移動後既有 manifest 不會暗中讀舊位置；缺工具時診斷能分辨「找不到」與「尚未檢查」。

### 4. 用現有 handoff 保存最小可續接狀態

**經驗：** 長工作中，來源存在、進度標籤與舊摘要都不能代替當前 checkout、未提交差異、實際 Gate 與中斷案例核對。保存來源 fingerprint、已完成 PASS、未完成案例及原始失敗後，才能有界續接；重跑未完成項目前仍需確認同一來源。相關案例：F003、F006、F011、F017–F021。

**建議：** 優先沿用 task record/handoff 與 SHA 驗證，不新增 session memory 資料庫或通用 Phase orchestration。檢查現有範例是否清楚包含：目標與範圍、目前 repo/branch/dirty state、決策及理由、已驗證／未驗證項目、下一條可執行命令、操作邊界。原始 log 存檔案並連結；交接只放必要摘要與路徑。

**驗收：** 以現有範例做一次 source 改變前後的 handoff：改變前可核對；來源變動後明確標 stale 並要求重驗，不能只更新 hash 後沿用舊結論。handoff 不得新增授權或把建立時間寫成最近驗證時間。

### 5. 保留 token 與學習效果的未知值，避免把設定當成果

**經驗：** 字元上限不是 token 上限；設定有技能不等於宿主載入；完成教材也不等於讀者能追程式。這次沒有同任務的模型用量對照，也沒有真人學習評估。相關案例：F004、F009，以及 F001–F024 中的使用限制。

**建議：** 延續現有 paired eval 與 usage 欄位；如要宣稱節省或教學改善，固定宿主、模型、任務、材料和工具，再記完整任務 input/output/cache usage、返工與答案品質。學習評估應由目標讀者回答來源可核對的內容題。沒有宿主 telemetry 時寫 unavailable。不要新增通用 token 換算公式或單靠字數宣稱省量。

**驗收：** README、skill 與報告中的效果主張能指回實際評估；缺 usage／真人樣本時保留未知，不以 skill 數、字元數或代理自評替代。

## 不要搬進通用框架

- shm_ipc 的 ABI、futex 演算法、C/C++ 測試矩陣、Phase 7–9 計畫與 WSL 資源門檻。
- 自動 retry、增加 sleep/timeout、放寬 Gate 或從部分證據自動推定 PASS。
- 新增 MCP server、依賴套件、常駐服務、全域 AI 設定或任何憑證。
- 新技能、token-diet、通用並行 agent 流程，除非現有多個獨立案例證明必要。
- F024 的 PID／OOM 因果推論；紀錄明確表示來源未被獨立確認。

## 建議修改順序

1. 先盤點目前 dirty diff 與現有測試，將上述五項標成已具備／缺口／不適用。
2. 只改現有 docs/skills/evals 最窄的位置；只有出現可重複的程式缺陷才改 helper。
3. 新增少量能失敗的正反 eval 或 unit fixture，不複製 shm_ipc 專用測試。
4. 跑框架 AGENTS.md 指定的受影響測試和 audit；portable 改動在 Windows、Linux/WSL 都驗。
5. 報告實際命令、退出碼、差異、未驗宿主和未量測效果；不要發布或推送。

建議報告只用於選擇下一個框架變更，不代表以上每項都必須改程式碼。若目前工作樹已涵蓋某項，核對證據後記為已具備並跳過。
