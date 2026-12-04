#include "control.h"

#include <atomic>
#include <cerrno>
#include <iostream>
#include <poll.h>
#include <string>
#include <thread>
#include <unistd.h>

using namespace std;

const char* const STOP_MESSAGE = "使用者已停止下載。";

namespace {

constexpr int INPUT_POLL_MS = 200;   // 輸入執行緒每次等待鍵盤輸入的時間

atomic<bool> stop_flag{false};       // 是否已要求停止下載
atomic<bool> listener_running{false};// 輸入執行緒是否應繼續執行
thread listener_thread;

// 將輸入指令轉為小寫，方便不分大小寫比對 q / quit / stop。
string lowercase(string text) {
    for (char& character : text) {
        if (character >= 'A' && character <= 'Z') {
            character = static_cast<char>(character - 'A' + 'a');
        }
    }
    return text;
}

// 去除前後空白後，判斷輸入是否為停止指令。
bool is_stop_command(const string& line) {
    const string whitespace = " \t";
    const string::size_type first = line.find_first_not_of(whitespace);
    if (first == string::npos) return false;
    const string::size_type last = line.find_last_not_of(whitespace);
    const string command = lowercase(line.substr(first, last - first + 1));
    return command == "q" || command == "quit" || command == "stop";
}

// 輸入執行緒主體。
// 不直接用 getline(cin) 阻塞，而是先用 poll 等待 stdin 可讀（最多 200ms），
// 這樣下載結束時主執行緒把 listener_running 設為 false，本執行緒就能自行結束並被 join。
void listen_for_stop_command() {
    string line;
    while (listener_running.load() && !stop_flag.load()) {
        pollfd descriptor{STDIN_FILENO, POLLIN, 0};
        const int ready = poll(&descriptor, 1, INPUT_POLL_MS);
        if (ready < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (ready == 0) continue;  // 逾時：回到迴圈檢查是否該結束

        char character = 0;
        const ssize_t count = read(STDIN_FILENO, &character, 1);
        if (count < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (count == 0) break;  // stdin 已關閉（EOF），不再讀取輸入

        if (character == '\n') {
            if (is_stop_command(line)) {
                request_stop();
                cout << "\n[控制] 收到停止指令，正在安全中斷連線...\n" << flush;
            }
            line.clear();
        } else if (character != '\r') {
            line += character;
        }
    }
}

}

// 設定停止旗標，通知下載與網路等待迴圈安全中斷。
void request_stop() {
    stop_flag.store(true);
}

// 查詢是否已收到停止請求。
bool stop_requested() {
    return stop_flag.load();
}

// 清除停止旗標（開始新下載前呼叫）。
void reset_stop() {
    stop_flag.store(false);
}

// 啟動背景輸入監聽執行緒。
void start_stop_listener() {
    stop_stop_listener();  // 避免重複啟動
    reset_stop();
    listener_running.store(true);
    listener_thread = thread(listen_for_stop_command);
}

// 通知輸入監聽執行緒結束並等待 join 完成。
void stop_stop_listener() {
    listener_running.store(false);
    if (listener_thread.joinable()) {
        listener_thread.join();
    }
}
