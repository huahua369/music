#include "ui/CrashDump.h"

#include <SDL3/SDL.h>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <DbgHelp.h>

#include <ctime>
#include <exception>
#include <filesystem>
#include <string>

#pragma comment(lib, "dbghelp.lib")

namespace music::diag {
namespace {

// 崩溃路径上不能依赖 CRT 的堆（可能已经损坏），路径与缓冲全部走栈/静态。
void write_dump(EXCEPTION_POINTERS* ep)
{
	wchar_t dir[MAX_PATH] = {};
	std::filesystem::path target;

	// 首选用户数据目录（与 playback.json 同级的 dumps/）；失败退回 %TEMP%。
	if (char* pref = SDL_GetPrefPath("music", "MusicPlayer"))
	{
		target = std::filesystem::path(pref) / L"dumps";
		SDL_free(pref);
	}
	else
	{
		wchar_t temp[MAX_PATH] = {};
		if (GetTempPathW(MAX_PATH, temp))
			target = std::filesystem::path(temp) / L"music-dumps";
	}
	if (target.empty())
		return;

	wchar_t name[64] = {};
	const std::time_t now = std::time(nullptr);
	std::tm lt_buf{};
	localtime_s(&lt_buf, &now);
	std::wcsftime(name, 64, L"music-%Y%m%d-%H%M%S.dmp", &lt_buf);
	target /= name;

	std::error_code ec;
	std::filesystem::create_directories(target.parent_path(), ec);
	if (ec)
		return;

	HANDLE file = CreateFileW(target.c_str(), GENERIC_WRITE, 0, nullptr,
		CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (file == INVALID_HANDLE_VALUE)
		return;

	MINIDUMP_EXCEPTION_INFORMATION info{};
	info.ThreadId = GetCurrentThreadId();
	info.ExceptionPointers = ep;
	info.ClientPointers = FALSE;
	MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), file,
		static_cast<MINIDUMP_TYPE>(MiniDumpNormal |
			MiniDumpWithIndirectlyReferencedMemory),
		ep ? &info : nullptr, nullptr, nullptr);
	CloseHandle(file);
}

LONG CALLBACK seh_filter(EXCEPTION_POINTERS* ep)
{
	write_dump(ep);
	// 让进程按默认方式继续崩溃（WER / 退出码保持原样）。
	return EXCEPTION_CONTINUE_SEARCH;
}

// std::terminate（如未捕获 C++ 异常）不走 SEH 过滤器，单独挂钩。
// 转储里没有异常上下文，但调用栈仍然完整。
void terminate_hook()
{
	write_dump(nullptr);
	std::abort();
}

} // namespace

void install_crash_dump()
{
	SetUnhandledExceptionFilter(&seh_filter);
	std::set_terminate(&terminate_hook);
}

} // namespace music::diag
