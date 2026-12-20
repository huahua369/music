#include "AppLog.h"

#include <chrono>
#include <cstdio>
#include <ctime>
#include <mutex>

namespace music::ui {
namespace {

constexpr std::uint64_t kMaxLogBytes = 1024 * 1024;

std::mutex g_mutex;
std::FILE* g_file = nullptr;
std::filesystem::path g_path;
std::filesystem::path g_rotated_path;
std::uint64_t g_bytes = 0;

bool open_locked(bool truncate)
{
#if defined(_WIN32)
	_wfopen_s(&g_file, g_path.c_str(), truncate ? L"wb" : L"ab");
#else
	g_file = std::fopen(g_path.string().c_str(), truncate ? "wb" : "ab");
#endif
	return g_file != nullptr;
}

void close_locked()
{
	if (g_file)
	{
		std::fclose(g_file);
		g_file = nullptr;
	}
}

void rotate_locked()
{
	close_locked();
	std::error_code ec;
	std::filesystem::remove(g_rotated_path, ec);
	ec.clear();
	std::filesystem::rename(g_path, g_rotated_path, ec);
	g_bytes = 0;
	open_locked(true);
}

std::string timestamp_now()
{
	const std::time_t t = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
	std::tm tm{};
#if defined(_WIN32)
	localtime_s(&tm, &t);
#else
	localtime_r(&t, &tm);
#endif
	char buf[32] = {};
	std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tm);
	return buf;
}

} // namespace

bool app_log_init(const std::filesystem::path& dir)
{
	std::lock_guard lock(g_mutex);
	close_locked();
	std::error_code ec;
	std::filesystem::create_directories(dir, ec);
	if (ec)
		return false;
	g_path = dir / "music.log";
	g_rotated_path = dir / "music.log.1";
	g_bytes = std::filesystem::file_size(g_path, ec);
	if (ec)
		g_bytes = 0;
	if (g_bytes > kMaxLogBytes)
	{
		// 上次运行留下的日志已超上限：先轮转一份，再从空文件开始记。
		std::filesystem::remove(g_rotated_path, ec);
		ec.clear();
		std::filesystem::rename(g_path, g_rotated_path, ec);
		g_bytes = 0;
		return open_locked(true);
	}
	return open_locked(false);
}

void app_log(const char* level, const std::string& message)
{
	std::lock_guard lock(g_mutex);
	if (!g_file)
		return;
	const std::string line = timestamp_now() + " [" + (level ? level : "INFO") + "] " + message + "\n";
	std::fwrite(line.data(), 1, line.size(), g_file);
	std::fflush(g_file);
	g_bytes += line.size();
	if (g_bytes > kMaxLogBytes)
		rotate_locked();
}

void app_log_shutdown()
{
	std::lock_guard lock(g_mutex);
	close_locked();
	g_bytes = 0;
}

} // namespace music::ui
