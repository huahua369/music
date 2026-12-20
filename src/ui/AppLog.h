#pragma once

#include <filesystem>
#include <string>

namespace music::ui {

// 滚动日志：写到 <dir>/music.log，超过上限后轮转保留一份 music.log.1。
// 线程安全（后台线程也可调用）；未 init 或 init 失败时 app_log 是无操作。
bool app_log_init(const std::filesystem::path& dir);
void app_log(const char* level, const std::string& message);
void app_log_shutdown();

} // namespace music::ui
