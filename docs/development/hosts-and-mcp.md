# AI 宿主與 MCP

Codex、Claude Code、OpenCode 可作為開發宿主；建置、測試和 benchmark 仍在 WSL Linux 執行。Windows 與 WSL 的 PATH、安裝位置及登入狀態各自獨立。

| 宿主 | 規則 | Skills | 專案設定 |
|---|---|---|---|
| Codex | AGENTS.md | .agents/skills/ | .codex/config.toml |
| Claude Code | CLAUDE.md 匯入 AGENTS.md | .claude/skills/ | .claude/settings.json、.mcp.json |
| OpenCode | AGENTS.md | .agents/skills/ | opencode.json |

Skills 由相同唯讀框架來源配置；不要分別編輯副本。檔案存在、manifest clean、宿主能探索與新 session 實際載入，是不同狀態。缺少宿主載入證據時標未知。CLI 版本只能證明該 shell 找得到執行檔，不能代替桌面宿主或 session 行為驗收。

## MCP

本專案目前未配置外部 MCP server。Phase 0 可用本機檔案、Python 與 shell 完成，不需要為了「有 MCP」而新增服務。若後續任務需要外部資料或操作，先說明用途、資料流與權限，再依當下宿主版本文件設定並實測連線。憑證只放宿主登入或本機環境，不寫進 repo。

空 MCP 設定不代表宿主完全沒有 MCP；使用者、組織或外掛仍可能提供其他工具。本專案不更動那些設定。

## 驗收方式

新 session 從 repo 根目錄啟動。請宿主指出目前 Phase、Gate 與指定章節，再核對宿主載入紀錄；回答正確不等於技能已自動載入。當前可確認的範圍見 [框架觀察](../framework/README.md)。不要把歷史版本、一次性 PATH 結果或配置檔存在寫成目前宿主已驗收。
