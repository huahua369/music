// music.cpp: 定义应用程序的入口点。
//

#include "ui/VguiHost.h"

#include <SDL3/SDL.h>
#include <vgui/vgui.h>

#include <cstdio>
#include <cstring>

#ifdef _DEBUG
#include <crtdbg.h>
#endif

int main(int argc, char* argv[])
{
#ifdef _DEBUG
	_CrtSetReportMode(_CRT_ASSERT, _CRTDBG_MODE_FILE);
	_CrtSetReportFile(_CRT_ASSERT, _CRTDBG_FILE_STDERR);
	_CrtSetReportMode(_CRT_ERROR, _CRTDBG_MODE_FILE);
	_CrtSetReportFile(_CRT_ERROR, _CRTDBG_FILE_STDERR);
#endif

	bool smoke_test = false;
	for (int i = 1; i < argc; ++i)
	{
		if (std::strcmp(argv[i], "--smoke-test") == 0)
			smoke_test = true;
	}

	const int sdl_version = SDL_GetVersion();
	std::printf("music player bootstrap\n");
	std::printf("SDL3 %d.%d.%d\n",
		SDL_VERSIONNUM_MAJOR(sdl_version),
		SDL_VERSIONNUM_MINOR(sdl_version),
		SDL_VERSIONNUM_MICRO(sdl_version));
	std::printf("vgui %s\n", vgui_version());

	music::ui::VguiHost host;
	if (!host.create("music — 本地音乐播放器", 1120, 760))
	{
		std::fprintf(stderr, "无法创建 vgui 窗口\n");
		return 1;
	}

	// 冒烟测试只渲染约 2 秒，便于 CI/命令行验证窗口与 GPU 链路。
	const int code = host.run(smoke_test ? 120 : 0);
	std::printf("[main] run returned %d\n", code);
	std::fflush(stdout);
	std::printf("[main] destroying host\n");
	std::fflush(stdout);
	return code;
}
