# shm_ipc 開發約定

本專案用於學習 Linux 系統軟體與韌體工程，重點是能解釋設計、重跑測試並說明保證邊界。權威規格是 [docs/PLAN.md](docs/PLAN.md)，目前進度見 [PROGRESS.md](PROGRESS.md)。原始 v3 Markdown 與舊 HTML 保留作來源；修改規格只改 `docs/PLAN.md`，不要同時維護兩份。

## 工作範圍

- `shm_ipc` 可修改。相鄰的 `ai-general-framework` 僅供唯讀參考；執行其中的 Python 時使用 `-B`，避免寫入 bytecode。框架使用經驗與改善提案留在 `docs/framework/`。
- 先讀進度，再讀 PLAN §0、§15 目前 Phase 及其「讀」欄列出的章節。一次完成一個 Phase；Gate 通過、留下報告後才進入下一階段。
- 優先順序：正確性、存活與 crash 邊界、可重現性、效能、實驗。遵守 PLAN 的 D1–D25、Non-Goals、相依套件與資源上限；不預做後續 Phase。
- 規格矛盾或無法成立時，先記錄原因與最小修正到 `docs/deviations.md`，再依修正執行。不得悄悄換演算法，也不得增加 sleep、retry、timeout 掩蓋失敗。
- 專案命令在 WSL 的 Linux 檔案系統執行。Windows 宿主從本目錄使用 `python scripts/dev.py <命令> ...`；Linux/WSL 可直接執行。編譯最多 `-j4`、測試預設循序、同時最多兩個 session。
- 不自行使用 sudo；缺必要套件時列出實際缺項、安裝指令與 BLOCKED。不要更動全域 AI 設定或登入資訊。

## 實作與證據

三語言核心互不依賴，所有 syscall 經 L0 sys；協定檢查不可使用會在 Release 被移除的 assert。共享欄位一次讀入區域值、驗證後使用；阻塞前 flush。細節依當前 Phase 讀取 PLAN。

每次報告列出實際命令、退出碼、重要結果及未驗證範圍。`SKIPPED`、檔案已配置、靜態閱讀與實際功能通過是不同狀態。Gate 未過不得標為 PASS。每階段完成後依 PLAN 建立本地 commit 與 `phase-N` tag；公開推送與發布依使用者當次指示。

## 教學與文字

使用者有 C/C++ 背景，目標是 Linux 系統軟體與韌體面試。採先完成實作、再詳細帶讀的方式；Rust 與 memory ordering 不預設已熟悉。從具體輸入追到判斷、狀態、資源歸屬與失敗路徑，提供可重跑命令、設計理由與面試追問；不強制先作答才給解說。

文件與程式註解用自然的台灣繁體中文；程式輸出、log、錯誤訊息與 JSON key 用英文。避免宣傳語、固定結語、空泛形容和生成署名。不要虛構使用者實作經歷、量測數字或工具載入紀錄。

## 按需入口

- [SKILLS.md](SKILLS.md)：教學、追程式、除錯與審查技能。
- [SCRIPTS.md](SCRIPTS.md)：目前可執行的命令與後續工具。
- [REFERENCE.md](REFERENCE.md)：規格、官方資料與既有作品的使用範圍。
- [開發環境](docs/development/README.md)：建置、宿主與共享框架設定。
- 若本機存在 `.agf/managed/project-rules.md`，需要框架工具時再讀取；它是補充指引，不能取代本專案與使用者的規則。全新 clone 沒有 `.agf/` 時，依開發環境文件重建；專案本身的 Phase 0 工具不依賴框架。
