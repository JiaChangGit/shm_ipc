# Codex、Claude Code 與 OpenCode

專案的開發、測試與 benchmark 都在 WSL 的 Linux 檔案系統執行。AI 工具可以從 Windows 桌面開啟專案，也可以在 WSL 終端機啟動；需要編譯或執行程式時，仍使用 WSL 內的工具。Windows 和 WSL 各有自己的 PATH、安裝位置與登入狀態，不能用其中一邊的探測結果代替另一邊。

## 規則與技能從哪裡來

| 工具 | 專案規則 | 技能入口 | 原生設定 |
|---|---|---|---|
| Codex | 根目錄 `AGENTS.md` | `.agents/skills/` | `.codex/config.toml` |
| Claude Code | `CLAUDE.md` 匯入 `AGENTS.md` | `.claude/skills/` | `.claude/settings.json`、`.mcp.json` |
| OpenCode | 根目錄 `AGENTS.md` | `.agents/skills/`，另支援 `.claude/skills/` 相容入口 | `opencode.json` |

技能的用途與更新方式見 [SKILLS.md](../../SKILLS.md)。兩份技能目錄來自同一份框架來源，不分別手改。OpenCode 可能同時發現相容入口；驗收時確認實際列出的技能及來源，不能因為檔案存在就宣稱宿主已載入。

Codex 的專案設定要在受信任的專案中才會載入。本專案的 TOML 只保留空的 MCP 表，模型與執行權限沿用宿主設定。[官方設定說明](https://learn.chatgpt.com/docs/config-file/config-basic)解釋了專案設定的位置與優先順序。

Claude Code 的共用設定只關閉 commit、PR 與 session link 的自動署名，避免在提交文字附加固定樣板；技術決策、驗證紀錄與框架經驗仍照實記錄。這使用官方支援的 `attribution` 子欄位，沒有使用較新版才支援的 `attribution: false` 簡寫。參見 [Claude Code attribution](https://code.claude.com/docs/en/settings-reference#attribution)。

OpenCode 會讀取 `AGENTS.md`，所以 `opencode.json` 不再重複匯入同一檔案。V2 不以 `CLAUDE.md` 作後備規則入口。技能目錄與規則的探索方式分別見 [Skills](https://opencode.ai/docs/skills) 與 [Instructions](https://opencode.ai/docs/instructions/)。

## 先確認設定，再確認行為

從專案根目錄啟動工具的新工作階段，避免沿用設定建立前的快取。若使用 WSL 終端機：

```bash
cd /home/user/src/shm_ipc
codex --version
claude --version
opencode --version
```

這些版本命令只檢查目前 shell 找得到的執行檔。桌面版可用、不在 WSL PATH 中，是兩個可以同時成立的狀態。

接著用一個很小的唯讀任務確認規則與技能：

> 請指出目前尚未完成的 Phase、它的 Gate，以及本次要讀的規格章節；先不要實作下一階段。

再請工具依 `guide-learning` 帶讀 `scripts/ipc_pattern.py` 的一筆測試向量。核對它引用的規格、檔案及結果，並查看宿主提供的技能載入紀錄。能回答問題不等於證明技能被載入；缺少宿主紀錄時，把這一項保留為未確認。教學品質還需要實際閱讀與練習，不能由設定檢查代替。

Claude Code 可用 `/status` 查看設定來源，並以 `/mcp` 查看連線。OpenCode 的技能探索規則與 V1、V2 差異以安裝版本及當下官方文件為準；不要把另一個版本的設定直接貼進去。

## MCP 目前的配置

Phase 0 的工作是讀寫專案檔案、執行本機 Python 與蒐集工具版本，原生檔案工具和 shell 就能完成。因此這次配置了三個宿主的 MCP 入口，沒有新增外部 server，也沒有安裝 Node 套件、啟動常駐程序或登入第三方服務。

| 位置 | 本專案增加的 server |
|---|---|
| `.codex/config.toml` 的 `[mcp_servers]` | 0 |
| `.mcp.json` 的 `mcpServers` | 0 |
| `opencode.json` 的 `mcp` | 0 |

這些空設定不表示整個宿主沒有 MCP。使用者、組織與既有外掛仍可能提供其他工具；本專案沒有改寫那些設定。

真的需要新增 MCP 時，先寫清楚它要補足的用途，例如查詢目前 API 文件或讀取已授權的 GitHub 資料，再依宿主版本配置。選型與驗收記錄要包含來源、工具能力、會送出的資料、鑑別方式、是否實際連線，以及一個可核對結果的小任務。只列出 server 名稱，不能當成連線成功。

三個宿主的檔案格式不同，尤其要注意：

- Codex 的一般專案 MCP 設定在 TOML 的 `[mcp_servers.<name>]`；根目錄 `.mcp.json` 不會自動取代它。[Codex MCP 文件](https://learn.chatgpt.com/docs/extend/mcp?surface=cli)列出設定與狀態檢查方式。
- Claude Code 的專案 server 放在根目錄 `.mcp.json` 的 `mcpServers`。遠端 HTTP entry 要明寫 `"type": "http"`，只有 `url` 的 entry 會被當成錯誤的 stdio 設定。[Claude Code MCP 文件](https://code.claude.com/docs/en/mcp#project-scope)說明專案範圍與載入方式。
- OpenCode V1 直接把 server 放在 `mcp` 下，使用 `enabled`；V2 的原生格式是 `mcp.servers`，使用相反語意的 `disabled`。目前的空 `mcp` 不引入任一版專用欄位。新增 server 前先執行 `opencode --version`，參照 [V1 遷移說明](https://opencode.ai/docs/migrate-v1/#mcp-servers)與 [V2 MCP 文件](https://opencode.ai/docs/mcp-servers)。

憑證放在宿主登入或本機環境設定，不寫進共用 JSON、TOML、測試報告或命令列範例。

## 這次查核的範圍

文件查核日期：2026-11-13。上方連結均為本次實際閱讀的官方來源。

| 項目 | 觀察與限制 |
|---|---|
| Codex | Windows CLI 回報 `codex-cli 0.167.0-alpha.4.1`。Phase 1 的宿主技能清單已列出本專案四個技能，本輪也實際讀取 `guide-learning/SKILL.md`；其他技能的自動選用與跨宿主行為仍未驗收 |
| WSL Claude Code | `which claude` 回傳 1；目前非互動 WSL PATH 未找到執行檔，未驗證宿主載入 |
| WSL OpenCode | `which opencode` 回傳 1；目前非互動 WSL PATH 未找到執行檔，未驗證宿主載入 |
| 共用設定 | JSON／TOML 的語法驗證由本機解析器檢查；沒有將語法通過寫成宿主行為驗收 |
| 外部 MCP | 本專案新增 0 個 server，沒有外部連線測試 |

後續安裝或切換宿主後，更新這張表的版本、命令與實際觀察，不回填未執行的成功結果。
