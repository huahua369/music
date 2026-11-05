// music.cpp: 定义应用程序的入口点。
//

#include "music.h"

#include <SDL3/SDL.h>
#include <vgui/vgui.h>

using namespace std;

int main(int argc, char* argv[])
{
	(void)argc;
	(void)argv;

	SDL_version sdl_version{};
	SDL_GetVersion(&sdl_version);

	cout << "music player bootstrap" << endl;
	cout << "SDL3 " << static_cast<int>(sdl_version.major) << '.'
		<< static_cast<int>(sdl_version.minor) << '.'
		<< static_cast<int>(sdl_version.patch) << endl;
	cout << "vgui " << vgui_version() << endl;

	return 0;
}
