// music.cpp: 定义应用程序的入口点。
//

#include "audio/AudioEngine.h"
#include "ui/VguiHost.h"

#include <SDL3/SDL.h>
#include <vgui/vgui.h>

#if defined(_WIN32)
#include <windows.h>
#endif

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace std::chrono_literals;

// 无窗口音频冒烟测试：播放 → 暂停 → seek → 停止。
int run_audio_test(const std::string& path)
{
	music::audio::AudioEngine engine;
	if (!engine.initialize())
	{
		std::fprintf(stderr, "[audio-test] 初始化失败: %s\n",
			engine.last_error().c_str());
		return 1;
	}
	engine.set_volume(0.35f);
	engine.play_file(path);
	std::printf("[audio-test] file: %s\n", path.c_str());

	auto wait_state = [&engine](music::audio::PlayerState want, int timeout_ms)
	{
		const auto deadline = std::chrono::steady_clock::now() +
			std::chrono::milliseconds(timeout_ms);
		music::audio::Snapshot snap = engine.snapshot();
		while (std::chrono::steady_clock::now() < deadline)
		{
			snap = engine.snapshot();
			if (snap.state == want || snap.state == music::audio::PlayerState::Error)
				return snap;
			std::this_thread::sleep_for(10ms);
		}
		return snap;
	};

	music::audio::Snapshot snap =
		wait_state(music::audio::PlayerState::Playing, 5000);
	if (snap.state != music::audio::PlayerState::Playing)
	{
		std::fprintf(stderr, "[audio-test] 播放启动失败: state=%s error=%s\n",
			music::audio::to_string(snap.state), snap.error.c_str());
		return 1;
	}
	std::printf("[audio-test] duration=%.0f ms, title=%s\n",
		snap.duration_ms, snap.title.c_str());
	if (snap.duration_ms <= 0.0)
	{
		std::fprintf(stderr, "[audio-test] 无法获取时长\n");
		return 1;
	}

	std::this_thread::sleep_for(700ms);
	const double pos_playing = engine.snapshot().position_ms;
	std::printf("[audio-test] 播放位置 %.0f ms\n", pos_playing);
	if (pos_playing < 50.0)
	{
		std::fprintf(stderr, "[audio-test] 播放位置未前进\n");
		return 1;
	}

	engine.pause();
	snap = wait_state(music::audio::PlayerState::Paused, 1000);
	if (snap.state != music::audio::PlayerState::Paused)
	{
		std::fprintf(stderr, "[audio-test] 暂停失败: state=%s\n",
			music::audio::to_string(snap.state));
		return 1;
	}
	const double pause_a = engine.snapshot().position_ms;
	std::this_thread::sleep_for(400ms);
	const double pause_b = engine.snapshot().position_ms;
	std::printf("[audio-test] 暂停位置 %.0f -> %.0f ms\n", pause_a, pause_b);
	if (std::fabs(pause_b - pause_a) > 80.0)
	{
		std::fprintf(stderr, "[audio-test] 暂停期间位置仍在变化\n");
		return 1;
	}

	engine.resume();
	std::this_thread::sleep_for(150ms);
	const double target = snap.duration_ms * 0.5;
	engine.seek(target);
	std::this_thread::sleep_for(600ms);
	snap = engine.snapshot();
	std::printf("[audio-test] seek %.0f ms -> 当前位置 %.0f ms\n",
		target, snap.position_ms);
	if (snap.position_ms < target - 50.0)
	{
		std::fprintf(stderr, "[audio-test] seek 未生效\n");
		return 1;
	}

	engine.stop();
	snap = wait_state(music::audio::PlayerState::Stopped, 1000);
	if (snap.state != music::audio::PlayerState::Stopped)
	{
		std::fprintf(stderr, "[audio-test] 停止失败: state=%s\n",
			music::audio::to_string(snap.state));
		return 1;
	}

	std::printf("[audio-test] ok\n");
	return 0;
}

int run_player(const std::vector<std::string>& args)
{
	bool smoke_test = false;
	int smoke_frames = 120;
	const char* audio_test_file = nullptr;
	const char* open_file = nullptr;
	for (std::size_t i = 1; i < args.size(); ++i)
	{
		const std::string& arg = args[i];
		if (arg == "--smoke-test")
			smoke_test = true;
		else if (arg == "--frames" && i + 1 < args.size())
			smoke_frames = std::atoi(args[++i].c_str());
		else if (arg == "--audio-test" && i + 1 < args.size())
			audio_test_file = args[++i].c_str();
		else if (arg == "--open" && i + 1 < args.size())
			open_file = args[++i].c_str();
	}
	if (smoke_frames < 1)
		smoke_frames = 1;

	const int sdl_version = SDL_GetVersion();
	std::printf("music player bootstrap\n");
	std::printf("SDL3 %d.%d.%d\n",
		SDL_VERSIONNUM_MAJOR(sdl_version),
		SDL_VERSIONNUM_MINOR(sdl_version),
		SDL_VERSIONNUM_MICRO(sdl_version));
	std::printf("vgui %s\n", vgui_version());

	if (audio_test_file)
		return run_audio_test(audio_test_file);

	music::ui::VguiHost host;
	if (!host.create("music — 本地音乐播放器", 1120, 760))
	{
		std::fprintf(stderr, "无法创建 vgui 窗口\n");
		return 1;
	}

	// 冒烟测试渲染指定帧数后退出，便于 CI/命令行验证窗口与 GPU 链路。
	if (open_file)
		host.play_file(open_file);
	return host.run(smoke_test ? smoke_frames : 0);
}

#if defined(_WIN32)
std::string wide_to_utf8(const wchar_t* text)
{
	if (!text)
		return {};
	const int length = static_cast<int>(std::wcslen(text));
	if (length == 0)
		return {};
	const int bytes = WideCharToMultiByte(CP_UTF8, 0, text, length,
		nullptr, 0, nullptr, nullptr);
	if (bytes <= 0)
		return {};
	std::string result(static_cast<std::size_t>(bytes), '\0');
	WideCharToMultiByte(CP_UTF8, 0, text, length, result.data(), bytes,
		nullptr, nullptr);
	return result;
}
#endif

} // namespace

#if defined(_WIN32)
// Windows 的命令行参数原始形式是 UTF-16；统一转成 UTF-8 后再交给播放器，
// 这样含中文/日文等字符的文件路径不会经过系统 ANSI 代码页。
int wmain(int argc, wchar_t* argv[])
{
	std::vector<std::string> args;
	args.reserve(static_cast<std::size_t>(argc));
	for (int i = 0; i < argc; ++i)
		args.push_back(wide_to_utf8(argv[i]));
	return run_player(args);
}
#else
int main(int argc, char* argv[])
{
	std::vector<std::string> args;
	args.reserve(static_cast<std::size_t>(argc));
	for (int i = 0; i < argc; ++i)
		args.emplace_back(argv[i]);
	return run_player(args);
}
#endif
