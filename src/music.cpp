// music.cpp: 定义应用程序的入口点。
//

#include "ui/VguiHost.h"

#include <SDL3/SDL.h>
#include <vgui/vgui.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>

int main(int argc, char* argv[])
{
	bool smoke_test = false;
	int smoke_frames = 120;
	for (int i = 1; i < argc; ++i)
	{
		if (std::strcmp(argv[i], "--smoke-test") == 0)
			smoke_test = true;
		else if (std::strcmp(argv[i], "--frames") == 0 && i + 1 < argc)
			smoke_frames = std::atoi(argv[++i]);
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

	music::ui::VguiHost host;
	if (!host.create("music — 本地音乐播放器", 1120, 760))
	{
		std::fprintf(stderr, "无法创建 vgui 窗口\n");
		return 1;
	}

	// 冒烟测试渲染指定帧数后退出，便于 CI/命令行验证窗口与 GPU 链路。
	return host.run(smoke_test ? smoke_frames : 0);
}
