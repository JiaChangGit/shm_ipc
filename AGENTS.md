# shm_ipc 開發約定

本專案用於學習 Linux 系統軟體與韌體工程，以 C 和 C++ 實作。權威規格是 [docs/PLAN.md](docs/PLAN.md)，進度見 [PROGRESS.md](PROGRESS.md)。原始 v3 Markdown 與舊 HTML 僅保留作來源；規格只維護在 PLAN。

## 工作範圍

- 本 repo 可修改；相鄰的 ai-general-framework 僅供唯讀參考，改善建議留在 docs/framework/。
- 開工先讀 HANDOFF.md、PROGRESS.md，再讀 PLAN §0、§15 當前 Phase 及「讀」欄指定章節。一次完成一個 Phase；Gate 通過並留下報告才往下走。
- 主線是 C11／C++20。Rust 是 Phase 9 後可重新評估的選配；目前不建 Rust、loom 或三語言工具鏈。
- 遵守 PLAN 的有效決策、Non-Goals、相依套件與資源限制；不預做後續 Phase。規格矛盾先記錄於 docs/deviations.md。
- 專案命令在 WSL Linux 檔案系統執行。Windows 使用 python scripts/dev.py <命令> 進 WSL。編譯最多 -j4、測試預設循序、同時最多兩個 session。
- 不自行使用 sudo；缺必要套件時列出實際缺項、安裝指令與 BLOCKED。不要改全域 AI 設定或登入資訊。

## 實作與證據

C 與 C++ 核心互不依賴；所有 syscall 經 L0 sys。協定檢查不可使用 Release 會移除的 assert。共享欄位每次只讀入區域值，驗證後才使用；阻塞前 flush。細節依當前 Phase 的 PLAN 章節。

報告列出實際命令、退出碼、重要結果與未驗範圍。SKIPPED、檔案存在、靜態閱讀、局部案例與 Gate PASS 各自不同。Gate 未過不得標 PASS。每個 Phase 完成後依 PLAN 建立本地 commit 與 phase-N tag；公開推送依使用者當次指示。

## 教學與文字

使用者有 C／C++ 背景，目標是學會 Linux 系統軟體與韌體。先完成實作，再寫教材；不要假設熟悉 Rust 或 memory ordering。教材一章只講一件事，幾分鐘讀完，從一個會出錯的情況開始，給可以照著跑的命令。測試紀錄、規格節號和次數放 [evidence.md](docs/learning/evidence.md)，不放回章節裡。

文件與程式註解用自然的台灣繁體中文；程式輸出、log、錯誤訊息與 JSON key 用英文。避免宣傳語、固定結語、空泛形容和生成署名；不虛構使用者經歷、量測或工具載入紀錄。

## 按需入口

- [HANDOFF.md](HANDOFF.md)：當前進度與下一步，供跨 session 接手。
- [SKILLS.md](SKILLS.md)：目前不用安裝任何技能，以及原因。
- [SCRIPTS.md](SCRIPTS.md)：目前可執行命令；未實作項目會標示。
- [REFERENCE.md](REFERENCE.md)：規格、官方資料與既有作品的使用界線。
- [開發環境](docs/development/README.md)：建置、宿主與共享框架設定。
- 若 .agf/managed/project-rules.md 存在，只有需要框架工具時才讀；它是補充指引，不取代本專案規則。新 clone 沒有 .agf 時依開發環境文件重建；Phase 0 不依賴框架。
