#ifndef CONTROL_H
#define CONTROL_H

// 下載控制模組：管理「停止下載」旗標，以及獨立的鍵盤輸入執行緒。
// 輸入執行緒與下載執行緒只透過 atomic 旗標溝通，不需要額外的 mutex。

// 使用者停止下載時，各模組回報的統一訊息。
extern const char* const STOP_MESSAGE;

// 設定停止旗標（可由任何執行緒呼叫）。
void request_stop();

// 查詢是否已要求停止；recv / connect 等待迴圈會定期呼叫。
bool stop_requested();

// 清除停止旗標，開始新一輪下載前呼叫。
void reset_stop();

// 啟動輸入執行緒：使用者輸入 q / quit / stop 後按 Enter 即要求停止。
void start_stop_listener();

// 結束並 join 輸入執行緒；下載正常結束或停止後都要呼叫。
void stop_stop_listener();

#endif
