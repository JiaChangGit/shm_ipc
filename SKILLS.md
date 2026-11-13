# 技能入口

這裡只列目前專案用得到的技能。Codex 與 OpenCode 共用 `.agents/skills/`；Claude Code 使用 `.claude/skills/`。兩邊由同一份框架來源產生，請勿各自修改副本。需要改進通用行為時，先把案例記在[框架紀錄](docs/framework/README.md)，再於可寫的框架工作階段處理。

| 技能 | 何時使用 | 入口 |
|---|---|---|
| guide-learning | 帶讀已完成的階段，解釋概念、實驗與練習 | `.agents/skills/guide-learning/SKILL.md` |
| trace-code | 追一筆具體輸入、狀態變化與資源生命週期 | `.agents/skills/trace-code/SKILL.md` |
| debug-root-cause | 有實際失敗，需要建立假說、重現並驗證修正 | `.agents/skills/debug-root-cause/SKILL.md` |
| review-change | 審查指定變更的正確性與可行動問題 | `.agents/skills/review-change/SKILL.md` |

一般實作依 `AGENTS.md` 與 PLAN 進行，不必每次載入四個技能。完整規格閱讀時再從來源判斷是否需要 `read-research`；目前未安裝 SQL 等無關技能。

配置、差異檢查及更新命令見[開發環境](docs/development/README.md)。技能副本和 manifest 都是本機配置，不進版控；全新 clone 先執行 install，避免把既有的非受管理檔案誤當成可覆寫檔案。檔案存在與兩份內容一致只能證明配置成功；是否被宿主探索、載入及改善工作成果，需各自在新工作階段核對。當前紀錄見 [hosts-and-mcp.md](docs/development/hosts-and-mcp.md)。
