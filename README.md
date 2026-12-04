# C++ 網站離線下載程式

使用 C++17 與 POSIX socket 實作的 HTTP/1.1 網站離線下載工具（不依賴任何第三方 HTTP 函式庫），支援遞迴下載、外部網站控制、即時進度與統計、隨時停止與斷點續傳、多檔並行下載、檔案類型過濾及檔案大小限制。

## 環境與編譯方式

- **平台**：macOS / Linux（POSIX socket + pthread）
- **編譯器**：支援 C++17 的 `clang++` 或 `g++`

在專案根目錄執行以下指令即可編譯（無額外外部相依函式庫）：

```sh
c++ -std=c++17 -pthread -Wall -Wextra -pedantic \
    main.cpp ui.cpp url.cpp http.cpp downloader.cpp html_parser.cpp state.cpp control.cpp \
    -o downloader
```

## 模組與檔案結構

| 檔案 | 職責 |
|---|---|
| `main.cpp` | 程式進入點 |
| `ui.h` / `ui.cpp` | 命令列與互動模式參數解析、驗證、舊進度檔偵測與使用者選單 |
| `url.h` / `url.cpp` | URL 解析（scheme / host / port / path）與相對路徑轉絕對路徑 |
| `http.h` / `http.cpp` | 原生 TCP socket 連線、HTTP/1.1 GET 請求組裝、回應解析（`Content-Length`、`Transfer-Encoding: chunked`、3xx 重導向）、可中斷 `poll` + `recv` |
| `html_parser.h` / `html_parser.cpp` | HTML `href` / `src` 連結擷取與離線本機相對路徑改寫 |
| `downloader.h` / `downloader.cpp` | Worker thread pool、即時進度顯示執行緒、檔案類型／大小過濾與安全暫存檔寫入 |
| `state.h` / `state.cpp` | 下載佇列與去重集合、進度檔 `.downloader_progress` 原子寫入／驗證／舊檔清理 |
| `control.h` / `control.cpp` | 獨立鍵盤輸入監聽執行緒與 atomic 停止旗標 |
| `downloader` | 已編譯完成的執行檔（Apple Silicon macOS） |
| `tests/` | 各階段自動化測試腳本 |

## 使用方式

### 1. 命令列模式

```sh
./downloader <URL> <輸出目錄> [選項]
```

| 選項 | 說明 |
|---|---|
| `-h`, `--help` | 顯示使用說明 |
| `--depth N` | 遞迴下載最大深度，非負整數（預設 `0`，只下載起始頁） |
| `--allow-external` | 允許下載不同 host 的外部網站（外部資源存於 `<輸出目錄>/<host>/`） |
| `--concurrency N` | 同時下載檔案上限，範圍 `1~64`（預設 `1`） |
| `--types LIST` | 只下載指定檔案類型，逗號分隔（例如 `jpg,png`，同時比對副檔名與 `Content-Type`） |
| `--min-size SIZE` | 只下載 ≥ 指定大小的檔案（支援 `B`、`KB`、`MB`、`GB`，例如 `100KB`） |
| `--max-size SIZE` | 只下載 ≤ 指定大小的檔案（例如 `5MB`） |

#### 常用示範指令

```sh
# 遞迴深度 3、同時 5 檔下載
./downloader http://hsccl.mooo.com/index.htm ./site_out --depth 3 --concurrency 5

# 深度 5 且包含外部網站（hsccl.us.to 會存放在 ./site_ext/hsccl.us.to/）
./downloader http://hsccl.mooo.com/index.htm ./site_ext --depth 5 --allow-external --concurrency 5

# 只下載 JPG 圖片（自動掃描 HTML 找深層圖片，但不儲存 HTML）
./downloader http://hsccl.mooo.com/index.htm ./jpg_only --depth 5 --concurrency 5 --types jpg

# 檔案大小限制（只下載 100KB ~ 500KB 的檔案）
./downloader http://hsccl.mooo.com/index.htm ./size_out --depth 5 --concurrency 5 --min-size 100KB --max-size 500KB
```

### 2. 互動模式

不帶任何參數直接執行，依提示逐項輸入設定（直接按 Enter 套用預設值）：

```sh
./downloader
```

### 3. 停止 / 繼續 / 重新下載

- **隨時停止**：下載期間輸入 `q`（或 `quit`、`stop`）並按 Enter，程式會於 0.2 秒內安全中斷所有連線、刪除下載到一半的暫存檔，並將進度寫入 `<輸出目錄>/.downloader_progress`。
- **重新啟動**：若輸出目錄偵測到舊進度檔，會提示選擇：
  - 輸入 `1`（繼續下載）：沿用原設定，跳過已完成且存在於磁碟的檔案，只補抓未完成項目。
  - 輸入 `2`（重新下載）：先刪除上次已完成的檔案與變空的子目錄，再從頭完整下載。
- 若進度檔已損毀（例如缺少結尾標記、格式錯誤或含不安全路徑），程式會顯示警告並自動刪除壞進度檔，改為從頭下載。

## 設計說明與限制

- **僅支援 HTTP（非 HTTPS）**：依課程題目規格實作純 HTTP/1.1。
- **無 `Content-Length` 時的大小限制處理**：
  - 有 `Content-Length` 時於解析完 HTTP header、尚未接收 body 前即略過。
  - 無 `Content-Length`（例如 `Transfer-Encoding: chunked`）時：設定 `--max-size` 會在串流期間超過上限立即中止並刪暫存檔；設定 `--min-size` 則先接收至暫存檔，結束後檢查實際大小，未達下限即刪除不落盤。
- **DNS 查詢期間停止**：`getaddrinfo()` 為阻塞呼叫，若剛好在 DNS 解析當下輸入停止指令，會等解析返回（通常不到一秒）後立即生效；`connect` 與 `recv` 階段皆以 200ms 分段 `poll` 等待，可即時中斷。

## 執行測試

在專案根目錄執行：

```sh
sh tests/test_step2
sh tests/test_step3
sh tests/test_step4
sh tests/test_step5
sh tests/test_step6
sh tests/test_step7
sh tests/test_step8
```
