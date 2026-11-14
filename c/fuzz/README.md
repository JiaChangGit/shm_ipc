# Attach 與 queue 的記憶體影像 fuzz

這個 target 把不可信的共享記憶體當成輸入，檢查 attach、slot 與游標範圍檢查是否能保護本程序。它不啟動 Controller，也不測排程或 crash 後交付。

實作前已核對 [LLVM 的 libFuzzer 官方文件](https://llvm.org/docs/LibFuzzer.html)（2026-11-14）：target 是 `LLVMFuzzerTestOneInput`，同一程序會反覆呼叫它；core 使用 `-fsanitize=fuzzer-no-link` 保留 coverage，只有 fuzz target 在連結時加入 libFuzzer 的 main。`-max_total_time` 限制執行秒數，`-seed` 固定變異序列的起點；時限仍會影響實際執行次數。

## 從 U13 建立種子

在專案根目錄的 WSL/Linux 執行：

```bash
python3 -B scripts/build_all.py --engine c --preset fuzz
mkdir -p test-out/fuzz
build/c/fuzz/ipc-fuzz-corpus test-out/fuzz/initial-corpus
mkdir -p test-out/fuzz/artifacts
build/c/fuzz/ipc-fuzz-attach-recv test-out/fuzz/initial-corpus -max_total_time=120 -max_len=5125 -seed=1 -timeout=5 -rss_limit_mb=1024 -artifact_prefix=test-out/fuzz/artifacts/ -print_final_stats=1
```

corpus 目錄必須是新的，generator 使用 exclusive create，避免覆蓋舊種子。Fuzzer 會把新輸入加進 corpus；若要保留原始種子，先把該目錄複製到另一個工作目錄再跑。各命令成功 exit 0；120 秒 fuzz 沒有 sanitizer 診斷、crash、timeout 或 OOM，才符合本階段的 fuzz Gate。Clang 不含相符的 libFuzzer runtime 時，保留實際編譯錯誤再標示 SKIPPED，不以空目錄或未啟動的程序當成通過。

[make_corpus.c](make_corpus.c) 與 U13 的 [selftest.c](../src/selftest.c) 呼叫同一份 `ipc_corrupt_image_init` 與 `ipc_corrupt_mutate`。初始影像為 capacity 8、payload 64、POLL、五筆已發布資料，共 5120 bytes；並非 worker 的完整 workload。產物包含八個 lifecycle 值的有效影像，以及 seed 1 的前 64 次 U13 變異，合計 72 個種子。奇數次以 attach 後的 RUNNING 影像為變異起點；偶數次保留 attach 前的 READY 影像。

## 輸入格式與固定上限

| byte | 意義 |
|---|---|
| 0–3 | 操作前寫入的 lifecycle，u32 little-endian；短輸入缺少的高位視為 0 |
| 4 | bit 0 為 0：覆蓋後 attach；為 1：先 attach 再覆蓋 |
| 5 起 | 覆蓋在有效影像開頭，最多 5120 bytes；短輸入的其餘部分保留有效起始值 |

每次輸入先建立 64-byte 對齊的私有影像。覆蓋前或後分別嘗試 Producer、Consumer attach；成功的 endpoint 最多各做 32 次 `try_send`、`try_recv`，不呼叫等待 API。收到的長度不得超過私有 buffer，所有 Status 必須在已定義範圍；buffer 前後的 canary 也必須保留。這些約定被破壞時由測試 trap，Release 的 `NDEBUG` 不會移除檢查。

attach 後變異是額外的防禦檢查：即使對端再改 header 的 capacity、stride 或 total_bytes，endpoint 仍須使用 attach 時驗證並快取的組態。輸入也可改 head、tail 與 slot，因此合法結果包含 PROTOCOL_ERROR、INVALID_STATE、SESSION_ABORTED 或 WOULD_BLOCK；被拒絕不是 fuzz 失敗。target 結束前關閉 endpoint，影像沒有外部 fd 或 mapping 的生命週期。

這段時間內未發現問題，只代表這一批輸入與被探索到的路徑通過。coverage 數字不等於所有輸入、所有 ABI 欄位組合或所有併發時序已被證明安全。
