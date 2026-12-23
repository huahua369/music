// VguiHost.cpp: vgui 窗口宿主实现（设计图 M2 主界面）。
//
#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <ShObjIdl.h>
#endif
#include "VguiHost.h"

#include "AppIcon.h"
#include "DesktopLyrics.h"
#include "LyricHighlight.h"
#include "Smtc.h"
#include "AppLog.h"
#include "FileAssoc.h"
#include "i18n/I18n.h"

// 动态文案里翻译固定中文片段的简写（如 TZ("已加入 ") + name + TZ("：")）。
#define TZ(x) music::i18n::tg(x)
#define TZF(...) music::i18n::tgf(__VA_ARGS__)

#include <SDL3/SDL_tray.h>

#include "audio/AudioEngine.h"
#include "audio/AlgoSynth.h"
#include "audio/Dsp.h"
#include "audio/Spectrum.h"
#include "audio/Waveform.h"
#include "library/LibraryService.h"
#include "library/Lyrics.h"
#include "playback/PlayQueue.h"
#include "playback/PlaybackStore.h"
#include "playback/PlaylistIO.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cctype>
#include <ctime>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>
#include <optional>
#include <vgui/backend/vgui_sdl3.h>
#include <vgui/file_dialog.h>
#include <vgui/vgui.h>
#include <vgui/vgui_editor.h>

#include <SDL3/SDL.h>

namespace music::ui {
namespace {

// 0xAARRGGBB —— 与 design-exports/04-design-tokens.png 对齐。
// 这些颜色是**可变**全局：切主题时由 apply_palette() 重写。控件颜色在创建时
// 就烘进去了，无法逐控件刷新，所以切换主题后必须重建整棵 UI（见 rebuild_ui）。
bool g_dark_theme = true;
int g_theme_index = 0;
vgui_color kBackground  = 0xFF0F1218;
vgui_color kTopBar      = 0xFF12161E;
vgui_color kSideBar     = 0xFF141924;
vgui_color kPlayerBar   = 0xFF171C27;
vgui_color kCard        = 0xFF151A24;
vgui_color kText        = 0xFFE8EBF2;
vgui_color kMuted       = 0xFF98A2B6;
vgui_color kAccent      = 0xFF4C8DFF;
vgui_color kSelection   = 0xFF243B66;
vgui_color kHoverBg     = 0xFF1D2534;  // 导航行悬停底色（比侧边栏略亮）
vgui_color kBorder      = 0xFF232936;
// 文件缺失的曲目用琥珀色标出来（明暗主题下对比度都够），不随调色板变化。
constexpr vgui_color kMissing = 0xFFE0A33C;
constexpr vgui_color kTransparent = 0x00000000;  // PANEL：不绘制背景
constexpr vgui_color kInvisible   = 0x00FFFFFF;  // BUTTON：非 0 才覆盖主题底色，alpha=0 实现真透明
constexpr vgui_color kWhite       = 0xFFFFFFFF;

// 配色主题表（M2 只有明暗两套；现在扩展到六套）。dark 标记决定 pick()
// 取哪一列：新主题全部走深色列——它们的文字/悬浮 tint 都是中性偏暗色，
// 与各主题的强调色（accent/selection 全局）组合即可成立。
struct ThemePalette {
	const char* name;
	bool dark;
	vgui_color background, top_bar, side_bar, player_bar, card;
	vgui_color text, muted, accent, selection, hover_bg, border;
};

std::vector<ThemePalette> kThemes = {
	//                bg         top        side       bar        card       text       muted      accent     selection  hover      border
	{ "暗色", true, 0xFF0F1218, 0xFF12161E, 0xFF141924, 0xFF171C27, 0xFF151A24, 0xFFE8EBF2, 0xFF98A2B6, 0xFF4C8DFF, 0xFF243B66, 0xFF232C3D, 0xFF232936 },
	// Light 来自 04-design-tokens.png 的 Light mode。
	{ "亮色", false, 0xFFF5F7FB, 0xFFFFFFFF, 0xFFEDF1F8, 0xFFFFFFFF, 0xFFFFFFFF, 0xFF1A2233, 0xFF667085, 0xFF2F6FED, 0xFFDCE7FF, 0xFFE4EBF8, 0xFFD8DEE9 },
	{ "深空蓝", true, 0xFF0B1220, 0xFF0E1626, 0xFF101A2C, 0xFF121D30, 0xFF0F1928, 0xFFE2EAF6, 0xFF8CA0BC, 0xFF3FC6E4, 0xFF16394E, 0xFF16273C, 0xFF1D2B40 },
	{ "森林绿", true, 0xFF0E1512, 0xFF111A15, 0xFF132019, 0xFF15241B, 0xFF121D16, 0xFFE4EDE6, 0xFF94A89B, 0xFF5BC98C, 0xFF1F4030, 0xFF1A2B20, 0xFF223428 },
	{ "暗紫", true, 0xFF120F1A, 0xFF16121F, 0xFF191425, 0xFF1C1729, 0xFF171223, 0xFFEAE5F4, 0xFFA296B8, 0xFFA97FF5, 0xFF3A2A5C, 0xFF241C36, 0xFF2C2340 },
	{ "曜石黑", true, 0xFF000000, 0xFF050505, 0xFF070707, 0xFF0A0A0A, 0xFF080808, 0xFFEDEDED, 0xFF8F8F8F, 0xFFFFB13D, 0xFF3D2E14, 0xFF161616, 0xFF1F1F1F },
	// 淡粉红：浅色系，粉白底 + 玫瑰强调。追加在表尾——已有主题的下标
	// 保持稳定，老用户持久化的选择不受影响。
	{ "淡粉红", false, 0xFFFBF2F5, 0xFFFDF4F8, 0xFFF7E6ED, 0xFFFFF5F9, 0xFFFFFBFD, 0xFF4A2C38, 0xFFA87E8F, 0xFFD9568C, 0xFFFFD9E4, 0xFFFAE3EB, 0xFFF2CFDC },
	// 高对比：纯黑底 + 纯白字 + 黄强调，追加在表尾保持既有下标稳定。
	{ "高对比", true, 0xFF000000, 0xFF000000, 0xFF000000, 0xFF000000, 0xFF000000, 0xFFFFFFFF, 0xFFD8D8D8, 0xFFFFD600, 0xFF444400, 0xFF222222, 0xFFFFFFFF },
};
int theme_count() { return static_cast<int>(kThemes.size()); }
std::string g_custom_theme_name;      // 自定义主题名（ThemePalette.name 指向它）
bool g_custom_theme_loaded = false;

void apply_palette(int index)
{
	g_theme_index = std::clamp(index, 0, theme_count() - 1);
	const ThemePalette& t = kThemes[g_theme_index];
	g_dark_theme = t.dark;
	kBackground = t.background;
	kTopBar     = t.top_bar;
	kSideBar    = t.side_bar;
	kPlayerBar  = t.player_bar;
	kCard       = t.card;
	kText       = t.text;
	kMuted      = t.muted;
	kAccent     = t.accent;
	kSelection  = t.selection;
	kHoverBg    = t.hover_bg;
	kBorder     = t.border;
}

// 自定义主题：<数据目录>/themes/custom.json，11 个颜色字段齐全才追加成一套。
// 颜色写 "#RRGGBB"、"#AARRGGBB" 或数字(0xAARRGGBB)；name/dark 可选。只在启动加载一次。
bool load_custom_theme(const std::filesystem::path& storage_dir)
{
	if (g_custom_theme_loaded)
		return true;
	const std::filesystem::path file = storage_dir / "themes" / "custom.json";
	std::ifstream in(file);
	if (!in)
		return false;
	try
	{
		nlohmann::json j;
		in >> j;
		if (!j.is_object())
		{
			app_log("ERROR", "custom theme: root is not an object");
			return false;
		}
		auto parse_color = [&j](const char* key) -> std::optional<vgui_color>
		{
			const auto it = j.find(key);
			if (it == j.end())
				return std::nullopt;
			if (it->is_number_integer() || it->is_number_unsigned())
			{
				const long long v = it->get<long long>();
				if (v < 0 || v > 0xFFFFFFFFLL)
					return std::nullopt;
				return static_cast<vgui_color>(static_cast<std::uint32_t>(v));
			}
			if (!it->is_string())
				return std::nullopt;
			std::string s = it->get<std::string>();
			if (!s.empty() && s.front() == '#')
				s.erase(s.begin());
			if (s.size() == 6)
				s = "FF" + s;
			if (s.size() != 8)
				return std::nullopt;
			try
			{
				return static_cast<vgui_color>(std::stoul(s, nullptr, 16));
			}
			catch (...)
			{
				return std::nullopt;
			}
		};
		ThemePalette p{};
		p.dark = j.value("dark", true);
		const char* keys[11] = { "background", "top_bar", "side_bar", "player_bar", "card",
			"text", "muted", "accent", "selection", "hover_bg", "border" };
		vgui_color* fields[11] = { &p.background, &p.top_bar, &p.side_bar, &p.player_bar,
			&p.card, &p.text, &p.muted, &p.accent, &p.selection, &p.hover_bg, &p.border };
		for (int i = 0; i < 11; ++i)
		{
			const auto c = parse_color(keys[i]);
			if (!c)
			{
				app_log("ERROR", std::string("custom theme: missing/invalid color ") + keys[i]);
				return false;
			}
			*fields[i] = *c;
		}
		std::string name = j.value("name", std::string("自定义"));
		if (name.empty())
			name = "自定义";
		g_custom_theme_name = std::move(name);
		p.name = g_custom_theme_name.c_str();
		kThemes.push_back(p);
		g_custom_theme_loaded = true;
		app_log("INFO", "custom theme loaded: " + g_custom_theme_name);
		return true;
	}
	catch (...)
	{
		app_log("ERROR", "custom theme parse failed");
		return false;
	}
}

// 按当前主题二选一，省得每个色值都写一遍 if。
vgui_color pick(vgui_color dark, vgui_color light)
{
	return g_dark_theme ? dark : light;
}

// 侧边栏一行的三部分。vgui 的 VGUI_BUTTON icon API 只支持 GPU 原生纹理，
// 程序化生成的 CPU 纹理不会绘制，但仍会预留 icon+gap 宽度，导致文字被推到
// 盒子中间却看不到图标。因此改用 PANEL + VGUI_IMAGE + LABEL 显式行布局：
// 图标一定能画出来，文字起点由布局精确控制。
struct NavRow
{
	vgui_widget* row   = nullptr;  // PANEL：点击目标 + 选中/悬停高亮
	vgui_widget* icon  = nullptr;  // 图标字形 VGUI_LABEL
	vgui_widget* label = nullptr;  // VGUI_LABEL
	vgui_color   text_base = 0;    // 常态文字色（悬停/取消悬停时用它还原）
	vgui_color   icon_base = 0;    // 常态图标色
	bool         active    = false;
	// 注意：vgui_widget_on_event 是单槽覆盖，点击与悬停必须共用同一个回调，
	// 所以行自己带上"点下去做什么"，而不是各自 new 一个 user 结构体。
	int          action    = 0;    // 0=切换页面 1=打开指定歌单 2=新建歌单
	int          page      = 0;    // action==0 时对应 kNavPages 的下标
	std::uint64_t playlist_id = 0; // action==1 时对应歌单 id
};

// ---- 设计 token（来自 04-design-tokens.png）----
constexpr float kTopBarH    = 58.0f;
constexpr float kSideBarW   = 220.0f;
constexpr float kPlayerBarH = 88.0f;
constexpr float kPlayerBarCompactAt = 760.0f;
constexpr float kContentPad = 28.0f;
constexpr float kRadiusCard  = 12.0f;
constexpr float kRadiusCover = 8.0f;

// 双击歌曲时最多整批入队的曲目数。10 万首的曲库（或空搜索词下的全量
// 列表）如果整批塞进播放队列，playback.json 每次节流落盘都要写几 MB，
// 队列页也要建同样多的行；超过这个数就只把「点击项所在专辑的连续段」
// 入队，并在提示栏说明。
constexpr std::size_t kMaxAutoQueue = 2000;

// 专辑页每批铺开的卡片数。每张卡 4 个控件 + 2 次文本测量，上千张一次建
// 完要 0.7 秒以上；分批铺让首屏稳定在 100ms 内，剩下的用「显示更多」补。
constexpr std::size_t kAlbumBatch = 120;

// ---- 程序图标 ----
// 绘制逻辑在 AppIcon.h，与 tools/make_icon.cpp 共用，保证窗口图标
// 与 exe 资源图标是同一张图。
static SDL_Surface* make_app_icon(int size)
{
	SDL_Surface* surf = SDL_CreateSurface(size, size, SDL_PIXELFORMAT_RGBA32);
	if (!surf)
		return nullptr;
	if (SDL_LockSurface(surf) != 0)
	{
		SDL_DestroySurface(surf);
		return nullptr;
	}

	// 直接逐行渲染到 surface（surface 有 pitch，不能整块拷贝）。
	std::vector<std::uint8_t> rgba = render_app_icon(size);
	std::uint8_t* pixels = static_cast<std::uint8_t*>(surf->pixels);
	for (int y = 0; y < size; ++y)
	{
		std::memcpy(pixels + static_cast<std::ptrdiff_t>(y) * surf->pitch,
			rgba.data() + static_cast<std::size_t>(y) * size * 4,
			static_cast<std::size_t>(size) * 4);
	}
	SDL_UnlockSurface(surf);
	return surf;
}

#ifdef _WIN32
// 任务栏缩略图按钮图标：GDI 程序化绘制的白色字形（透明底）。
// kind: 0 上一首 / 1 播放 / 2 暂停 / 3 下一首。
HICON make_transport_icon(int kind)
{
	constexpr int S = 32;
	BITMAPINFO bmi = {};
	bmi.bmiHeader.biSize = static_cast<DWORD>(sizeof(BITMAPINFOHEADER));
	bmi.bmiHeader.biWidth = S;
	bmi.bmiHeader.biHeight = -S;
	bmi.bmiHeader.biPlanes = 1;
	bmi.bmiHeader.biBitCount = 32;
	bmi.bmiHeader.biCompression = BI_RGB;
	void* bits = nullptr;
	HDC screen = GetDC(nullptr);
	HBITMAP color = CreateDIBSection(screen, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
	ReleaseDC(nullptr, screen);
	if (!color || !bits)
	{
		if (color)
			DeleteObject(color);
		return nullptr;
	}
	std::memset(bits, 0, static_cast<std::size_t>(S) * S * 4);
	HDC dc = CreateCompatibleDC(nullptr);
	HGDIOBJ old_color = SelectObject(dc, color);
	HBRUSH brush = CreateSolidBrush(RGB(255, 255, 255));
	HGDIOBJ old_brush = SelectObject(dc, brush);
	HGDIOBJ old_pen = SelectObject(dc, GetStockObject(NULL_PEN));
	auto rect = [&dc, brush](int x1, int y1, int x2, int y2) {
		RECT r{ x1, y1, x2, y2 };
		FillRect(dc, &r, brush);
	};
	auto tri = [&dc](int x1, int y1, int x2, int y2, int x3, int y3) {
		POINT pts[3] = { { x1, y1 }, { x2, y2 }, { x3, y3 } };
		Polygon(dc, pts, 3);
	};
	switch (kind)
	{
	case 0: rect(6, 7, 10, 25); tri(25, 7, 25, 25, 11, 16); break;
	case 1: tri(10, 7, 10, 25, 26, 16); break;
	case 2: rect(9, 7, 14, 25); rect(18, 7, 23, 25); break;
	default: tri(7, 7, 7, 25, 21, 16); rect(22, 7, 26, 25); break;
	}
	SelectObject(dc, old_pen);
	SelectObject(dc, old_brush);
	SelectObject(dc, old_color);
	DeleteObject(brush);
	DeleteDC(dc);
	HBITMAP mask = CreateBitmap(S, S, 1, 1, nullptr);
	ICONINFO info = {};
	info.fIcon = TRUE;
	info.hbmColor = color;
	info.hbmMask = mask;
	HICON icon = CreateIconIndirect(&info);
	DeleteObject(color);
	if (mask)
		DeleteObject(mask);
	return icon;
}
#endif

static void apply_app_icon(os_window* win)
{
	if (!win || !win->window)
		return;
	SDL_Surface* icon = make_app_icon(256);
	if (icon)
	{
		SDL_SetWindowIcon(win->window, icon);
		SDL_DestroySurface(icon);
	}
}

// ---- 程序化字形（播放控制，单色 + alpha，运行时由 tint 染色）----
struct Shell;  // 前置声明：下方生成函数仅按引用使用 Shell
enum class IconKind {
	Shuffle, Prev, Play, Pause, Next, Repeat, Back
};

struct IconCanvas {
	int w = 24, h = 24;
	std::vector<uint8_t> px;
	IconCanvas() : px(static_cast<size_t>(w) * h * 4, 0) {}
	void set(float x, float y, float cov)
	{
		const int ix = static_cast<int>(std::floor(x));
		const int iy = static_cast<int>(std::floor(y));
		if (ix < 0 || iy < 0 || ix >= w || iy >= h)
			return;
		const uint8_t a = static_cast<uint8_t>(std::clamp(cov, 0.0f, 1.0f) * 255.0f);
		uint8_t* p = &px[((size_t)iy * w + ix) * 4];
		p[0] = 255; p[1] = 255; p[2] = 255; p[3] = a;  // 白色字形，alpha=覆盖度
	}
};

static float sd_box(float x, float y, float cx, float cy, float hx, float hy)
{
	const float dx = std::fabs(x - cx) - hx;
	const float dy = std::fabs(y - cy) - hy;
	const float ox = std::max(dx, 0.0f), oy = std::max(dy, 0.0f);
	return std::hypot(ox, oy) + std::min(std::max(dx, dy), 0.0f);
}
static float sd_seg(float x, float y, float ax, float ay, float bx, float by, float r)
{
	const float dx = bx - ax, dy = by - ay;
	const float t = std::clamp(((x - ax) * dx + (y - ay) * dy) /
		(dx * dx + dy * dy + 1e-6f), 0.0f, 1.0f);
	return std::hypot(x - (ax + dx * t), y - (ay + dy * t)) - r;
}
static float sd_triangle(float x, float y,
	float ax, float ay, float bx, float by, float cx, float cy)
{
	const float d0 = sd_seg(x, y, ax, ay, bx, by, 0.0f);
	const float d1 = sd_seg(x, y, bx, by, cx, cy, 0.0f);
	const float d2 = sd_seg(x, y, cx, cy, ax, ay, 0.0f);
	const float d = std::min({ d0, d1, d2 });
	const auto cross = [](float px, float py, float qx, float qy, float rx, float ry)
		{ return (qx - px) * (ry - py) - (qy - py) * (rx - px); };
	const float c0 = cross(ax, ay, bx, by, x, y);
	const float c1 = cross(bx, by, cx, cy, x, y);
	const float c2 = cross(cx, cy, ax, ay, x, y);
	const bool inside = (c0 >= 0 && c1 >= 0 && c2 >= 0) || (c0 <= 0 && c1 <= 0 && c2 <= 0);
	return inside ? -d : d;
}

// 在 24x24 栅格上绘制一个单色字形，返回可供 vgui 染色的纹理。
static vgui_texture* make_glyph_icon(vgui_context* ui, IconKind kind)
{
	IconCanvas c;
	const float aa = 1.0f;
	for (int y = 0; y < c.h; ++y)
	{
		for (int x = 0; x < c.w; ++x)
		{
			const float fx = x + 0.5f, fy = y + 0.5f;
			float d = 1e9f;
			switch (kind)
			{
			case IconKind::Shuffle: {
				// 两条交叉折线 + 右端箭头（上下各一），经典 shuffle 轮廓。
				const float p1 = std::min({
					sd_seg(fx, fy, 3.0f, 7.0f, 8.0f, 7.0f, 1.3f),
					sd_seg(fx, fy, 8.0f, 7.0f, 15.0f, 17.0f, 1.3f),
					sd_seg(fx, fy, 15.0f, 17.0f, 18.0f, 17.0f, 1.3f) });
				const float p2 = std::min({
					sd_seg(fx, fy, 3.0f, 17.0f, 8.0f, 17.0f, 1.3f),
					sd_seg(fx, fy, 8.0f, 17.0f, 15.0f, 7.0f, 1.3f),
					sd_seg(fx, fy, 15.0f, 7.0f, 18.0f, 7.0f, 1.3f) });
				const float a1 = sd_triangle(fx, fy, 16.5f, 3.5f, 21.5f, 7.0f, 16.5f, 10.5f);
				const float a2 = sd_triangle(fx, fy, 16.5f, 13.5f, 21.5f, 17.0f, 16.5f, 20.5f);
				d = std::min({ p1, p2, a1, a2 });
				break;
			}
			case IconKind::Prev: {
				const float bar = sd_box(fx, fy, 5.0f, 12.0f, 1.7f, 7.0f);
				const float tri = sd_triangle(fx, fy, 19.0f, 4.5f, 19.0f, 19.5f, 8.0f, 12.0f);
				d = std::min(bar, tri);
				break;
			}
			case IconKind::Next: {
				const float bar = sd_box(fx, fy, 19.0f, 12.0f, 1.7f, 7.0f);
				const float tri = sd_triangle(fx, fy, 5.0f, 4.5f, 5.0f, 19.5f, 16.0f, 12.0f);
				d = std::min(bar, tri);
				break;
			}
			case IconKind::Play: {
				// 顶点略偏右，补偿三角形的视觉重心。
				d = sd_triangle(fx, fy, 7.0f, 4.0f, 7.0f, 20.0f, 19.5f, 12.0f);
				break;
			}
			case IconKind::Pause: {
				d = std::min(sd_box(fx, fy, 8.5f, 12.0f, 2.3f, 7.5f),
					sd_box(fx, fy, 15.5f, 12.0f, 2.3f, 7.5f));
				break;
			}
			case IconKind::Repeat: {
				// 矩形回路 + 上排右箭头 / 下排左箭头，表示列表循环。
				const float top = sd_seg(fx, fy, 6.0f, 8.5f, 17.0f, 8.5f, 1.3f);
				const float top_arrow = sd_triangle(fx, fy, 15.5f, 4.5f, 21.0f, 8.5f, 15.5f, 12.5f);
				const float left = sd_seg(fx, fy, 5.0f, 8.5f, 5.0f, 15.5f, 1.3f);
				const float bottom = sd_seg(fx, fy, 18.0f, 15.5f, 7.0f, 15.5f, 1.3f);
				const float bot_arrow = sd_triangle(fx, fy, 8.5f, 11.5f, 3.0f, 15.5f, 8.5f, 19.5f);
				const float right = sd_seg(fx, fy, 19.0f, 15.5f, 19.0f, 8.5f, 1.3f);
				d = std::min({ top, top_arrow, left, bottom, bot_arrow, right });
				break;
			}
			case IconKind::Back: {
				// 左向箭头：一条横杆 + 左侧三角箭头（歌词页返回主界面）。
				const float shaft = sd_seg(fx, fy, 9.0f, 12.0f, 20.0f, 12.0f, 1.5f);
				const float head = sd_triangle(fx, fy, 10.5f, 5.0f, 3.0f, 12.0f, 10.5f, 19.0f);
				d = std::min(shaft, head);
				break;
			}
			}
			if (d < 1e8f)
				c.set(fx, fy, std::clamp((aa - d) / (2.0f * aa), 0.0f, 1.0f));
		}
	}
	vgui_texture_desc desc = {};
	desc.width = c.w;
	desc.height = c.h;
	desc.stride = c.w * 4;
	desc.format = VGUI_TEXTURE_FORMAT_RGBA8;
	desc.pixels = c.px.data();
	return vgui_texture_create(ui, &desc);
}

// ---- 矢量字形绘制（离屏烘焙用）----
// 播放栏图标形状：box/seg/triangle 直接映射为 ovg 图元（圆环 = 中径
// 描边、圆弧 = arc+stroke）。坐标按 s = size/24 缩放，白色填充，运行时
// 由 tint 染色。
static void draw_glyph_vector(ovg_ctx_cb* cb, rvg_t* vg, IconKind kind, float s)
{
	auto box = [&](float cx, float cy, float hw, float hh)
	{
		cb->rectangle(vg, (cx - hw) * s, (cy - hh) * s,
			hw * 2 * s, hh * 2 * s);
		cb->fill(vg);
	};
	auto seg = [&](float x1, float y1, float x2, float y2, float hw)
	{
		cb->move_to(vg, x1 * s, y1 * s);
		cb->line_to(vg, x2 * s, y2 * s);
		cb->set_line_width(vg, hw * 2 * s);
		cb->stroke(vg);
	};
	auto tri = [&](float x1, float y1, float x2, float y2, float x3, float y3)
	{
		cb->move_to(vg, x1 * s, y1 * s);
		cb->line_to(vg, x2 * s, y2 * s);
		cb->line_to(vg, x3 * s, y3 * s);
		cb->close_path(vg);
		cb->fill(vg);
	};

	cb->set_source_rgba(vg, 1, 1, 1, 1);
	cb->set_line_cap(vg, VG_LINE_CAP_ROUND);
	cb->set_line_join(vg, VG_LINE_JOIN_ROUND);

	switch (kind)
	{
	case IconKind::Shuffle:
		seg(3.0f, 7.0f, 8.0f, 7.0f, 1.3f);
		seg(8.0f, 7.0f, 15.0f, 17.0f, 1.3f);
		seg(15.0f, 17.0f, 18.0f, 17.0f, 1.3f);
		seg(3.0f, 17.0f, 8.0f, 17.0f, 1.3f);
		seg(8.0f, 17.0f, 15.0f, 7.0f, 1.3f);
		seg(15.0f, 7.0f, 18.0f, 7.0f, 1.3f);
		tri(16.5f, 3.5f, 21.5f, 7.0f, 16.5f, 10.5f);
		tri(16.5f, 13.5f, 21.5f, 17.0f, 16.5f, 20.5f);
		break;
	case IconKind::Prev:
		box(5.0f, 12.0f, 1.7f, 7.0f);
		tri(19.0f, 4.5f, 19.0f, 19.5f, 8.0f, 12.0f);
		break;
	case IconKind::Next:
		box(19.0f, 12.0f, 1.7f, 7.0f);
		tri(5.0f, 4.5f, 5.0f, 19.5f, 16.0f, 12.0f);
		break;
	case IconKind::Play:
		tri(7.0f, 4.0f, 7.0f, 20.0f, 19.5f, 12.0f);
		break;
	case IconKind::Pause:
		box(8.5f, 12.0f, 2.3f, 7.5f);
		box(15.5f, 12.0f, 2.3f, 7.5f);
		break;
	case IconKind::Repeat:
		seg(6.0f, 8.5f, 17.0f, 8.5f, 1.3f);
		tri(15.5f, 4.5f, 21.0f, 8.5f, 15.5f, 12.5f);
		seg(5.0f, 8.5f, 5.0f, 15.5f, 1.3f);
		seg(18.0f, 15.5f, 7.0f, 15.5f, 1.3f);
		tri(8.5f, 11.5f, 3.0f, 15.5f, 8.5f, 19.5f);
		seg(19.0f, 15.5f, 19.0f, 8.5f, 1.3f);
		break;
	case IconKind::Back:
		seg(9.0f, 12.0f, 20.0f, 12.0f, 1.5f);
		tri(10.5f, 5.0f, 3.0f, 12.0f, 10.5f, 19.0f);
		break;
	}
}

// 离屏烘焙一枚矢量字形：矢量命令 → 离屏渲染 → vgui_texture。48×48
// （2× 逻辑尺寸）覆盖 200% DPI。烘焙失败回退 CPU 光栅化路径。
// 目标对象随进程生命周期存活（与字形纹理同寿命，不逐帧重建）。
static vgui_texture* bake_glyph_icon(vgui_context* ui, ovg_ctx_cb* cb,
	vgpu_ctx_t* vgctx, IconKind kind,
	std::vector<vgui_render_target*>& keep)
{
	// 4× 超采样烘焙 + GPU 线性缩小到最终尺寸：离屏 pass 无 MSAA，直接
	// 渲 48px 会硬锯齿；4× 渲染再缩小等效 4×MSAA 的平滑度。
	constexpr int N = 48;
	constexpr int SS = N * 4;   // 192

	// 超采样目标
	vgui_render_target_desc ss_desc{};
	vgui_render_target_desc_default(&ss_desc);
	ss_desc.width = SS;
	ss_desc.height = SS;
	vgui_render_target* ss_rt = vgui_render_target_create(ui, vgctx, cb, &ss_desc);
	if (!ss_rt)
		return make_glyph_icon(ui, kind);

	// 最终尺寸目标（color_tex 同样是 SAMPLER|COLOR_TARGET，可作 blit 目标）
	vgui_render_target_desc out_desc{};
	vgui_render_target_desc_default(&out_desc);
	out_desc.width = N;
	out_desc.height = N;
	vgui_render_target* out_rt = vgui_render_target_create(ui, vgctx, cb, &out_desc);

	struct BakeCtx { IconKind kind; };
	BakeCtx ctx{ kind };
	// submit = record + 独立 vgpu_render_frame：静态烘焙专用（create 阶段
	// 没有其它 pass 在飞）。回调在 submit 内同步执行，栈上 ctx 安全。
	const bool baked = vgui_render_target_submit(ss_rt,
		[](void* ud, ovg_ctx_cb* cb2, rvg_t* vg, int w, int h)
	{
		auto* bc = static_cast<BakeCtx*>(ud);
		draw_glyph_vector(cb2, vg, bc->kind,
			static_cast<float>(w) / 24.0f);
		(void)h;
	}, &ctx) != 0;

	vgui_texture* result = nullptr;
	if (baked && out_rt)
	{
		// GPU 线性缩小：超采样纹理 → 最终纹理（独立命令缓冲 + 提交，
		// 与应用的帧管线互不干扰）。
		vgpu_blit_texture(vgctx,
			vgui_render_target_native_texture(out_rt), N, N,
			vgui_render_target_native_texture(ss_rt), SS, SS);
		result = vgui_render_target_texture(out_rt);
	}
	keep.push_back(ss_rt);
	if (out_rt)
		keep.push_back(out_rt);
	if (!result)
	{
		keep.pop_back();
		keep.pop_back();
		vgui_render_target_destroy(ss_rt);
		if (out_rt)
			vgui_render_target_destroy(out_rt);
		return make_glyph_icon(ui, kind);
	}
	return result;
}

// 「无封面」占位：字体渲染的 ♪（GDI 光栅化 Segoe UI Symbol 的矢量字形）。
// 旧的 52×52 程序化位图在歌词页 260px / 专辑详情会被双线性放大成墨点；
// 字体字形任意尺寸都锐利。纹理为白色字形 + 亮度作 alpha，运行时由
// tint 染成主题色；真实封面与占位共用同一个 VGUI_IMAGE，只切换纹理。
static vgui_texture* make_note_placeholder(vgui_context* ui)
{
	constexpr int N = 256;
	std::vector<std::uint8_t> px(static_cast<std::size_t>(N) * N * 4, 0);

	HDC screen = GetDC(nullptr);
	HDC mem = screen ? CreateCompatibleDC(screen) : nullptr;
	if (screen)
		ReleaseDC(nullptr, screen);
	if (!mem)
		return vgui_texture_create(ui, nullptr);

	BITMAPV5HEADER bmi{};
	bmi.bV5Size = sizeof(bmi);
	bmi.bV5Width = N;
	bmi.bV5Height = -N;   // 负高 = 自上而下
	bmi.bV5Planes = 1;
	bmi.bV5BitCount = 32;
	bmi.bV5Compression = BI_BITFIELDS;
	bmi.bV5RedMask = 0x00FF0000u;
	bmi.bV5GreenMask = 0x0000FF00u;
	bmi.bV5BlueMask = 0x000000FFu;
	bmi.bV5AlphaMask = 0xFF000000u;
	void* bits = nullptr;
	HBITMAP dib = CreateDIBSection(mem, reinterpret_cast<const BITMAPINFO*>(&bmi),
		DIB_RGB_COLORS, &bits, nullptr, 0);
	HFONT font = CreateFontW(-180, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
		DEFAULT_CHARSET, OUT_TT_ONLY_PRECIS, CLIP_DEFAULT_PRECIS,
		ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI Symbol");
	if (dib && font)
	{
		auto* old_bmp = static_cast<HBITMAP>(SelectObject(mem, dib));
		auto* old_font = static_cast<HFONT>(SelectObject(mem, font));
		SetBkMode(mem, TRANSPARENT);
		SetTextColor(mem, RGB(255, 255, 255));
		RECT rc{ 0, 0, N, N };
		DrawTextW(mem, L"♪", 1, &rc,
			DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
		GdiFlush();

		// GDI 写的是预乘感观的 BGRA、alpha 通道恒 0：取亮度作覆盖度，
		// 颜色统一为白（tint 染色）。
		auto* src = static_cast<const std::uint8_t*>(bits);
		for (int i = 0; i < N * N; ++i)
		{
			const std::uint8_t b = src[i * 4 + 0];
			const std::uint8_t g = src[i * 4 + 1];
			const std::uint8_t r = src[i * 4 + 2];
			const std::uint8_t lum = static_cast<std::uint8_t>(
				std::max({ r, g, b }));
			px[i * 4 + 0] = 255;
			px[i * 4 + 1] = 255;
			px[i * 4 + 2] = 255;
			px[i * 4 + 3] = lum;
		}
		SelectObject(mem, old_bmp);
		SelectObject(mem, old_font);
	}
	if (dib)
		DeleteObject(dib);
	if (font)
		DeleteObject(font);
	DeleteDC(mem);

	vgui_texture_desc desc = {};
	desc.width = N;
	desc.height = N;
	desc.stride = N * 4;
	desc.format = VGUI_TEXTURE_FORMAT_RGBA8;
	desc.pixels = px.data();
	return vgui_texture_create(ui, &desc);
}

// ---- 示例占位数据（真实曲库与元数据在 M3 接入）----
struct DemoAlbum {
	const char* title;
	const char* artist;
	const char* year;
	vgui_color  art;
};
struct DemoTrack {
	const char* title;
	const char* artist;
	const char* album;
	const char* duration;
};

const DemoAlbum kDemoAlbums[] = {
	{ "霓虹夜航",   "棱镜乐团",      "2025", 0xFF6C5CE7 },
	{ "落日漫游",   "林间信号",      "2024", 0xFFC77D4A },
	{ "潮汐之间",   "Blue Hour Trio", "2026", 0xFF2BB3A3 },
	{ "静默序曲",   "白噪音计划",    "2023", 0xFFB04A6A },
};
const DemoTrack kDemoTracks[] = {
	{ "夜航", "棱镜乐团",      "霓虹夜航", "3:45" },
	{ "落日", "林间信号",      "落日漫游", "4:12" },
	{ "潮汐", "Blue Hour Trio", "潮汐之间", "5:08" },
	{ "序曲", "白噪音计划",    "静默序曲", "2:58" },
	{ "霓虹", "棱镜乐团",      "霓虹夜航", "3:20" },
	{ "信号", "林间信号",      "落日漫游", "4:50" },
};
// Lyrics 是全屏沉浸式页面：不进侧边栏导航（kNavPages），由顶栏「歌词」、
// 播放栏封面点击或 L 键进入，左上角 ← 箭头返回进入前的页面。
// ScanResults 是普通导航页：展示最近一次扫描的概要与分类明细。
enum class Page { Home, Songs, Albums, Artists, Playlists, Queue, Settings, ScanResults, Lyrics };
constexpr int kNavCount = 8;
const Page kNavPages[kNavCount] = {
	Page::Home, Page::Songs, Page::Albums, Page::Artists,
	Page::Playlists, Page::Queue, Page::Settings, Page::ScanResults
};
const char* kNavLabels[kNavCount] = {
	"首页", "歌曲", "专辑", "艺术家", "歌单", "队列", "设置", "扫描结果"
};
// 界面图标字形：前 8 项与 kNavLabels 同序，其后是「新建歌单」与音量档位。
enum NavGlyph {
	kGlyphHome, kGlyphSongs, kGlyphAlbums, kGlyphArtists,
	kGlyphPlaylists, kGlyphQueue, kGlyphSettings, kGlyphScan,
	kGlyphNewPlaylist,
	kGlyphMute, kGlyphVolumeLow, kGlyphVolumeMedium, kGlyphVolumeHigh,
	kGlyphCount
};
static_assert(kGlyphScan + 1 == kNavCount, "kNavLabels 与图标表顺序不一致");
const char* kSideGlyphs[kGlyphCount] = {
	"🏠",   // 首页
	"🎼",   // 歌曲
	"📜",   // 专辑
	"👤",   // 艺术家
	"🎹",   // 歌单
	"🎶",   // 队列
	"⚙",   // 设置
	"🔍",   // 扫描结果
	"+",   // 新建歌单
	"🔇",  // 静音
	"🔈",  // 低音量
	"🔉",  // 中音量
	"🔊",  // 高音量
};

// ---- 前向声明（匿名命名空间内，解决定义顺序）----
struct Shell;
void switch_page(Shell& shell, Page page);
void prompt_new_playlist(Shell& shell);

// 导航 / 链接 / 卡片 回调携带的上下文（分配一次，随进程生命周期存活）。
// 导航行不再需要 NavTarget：点击目标直接写进 NavRow（见 on_side_row_event）。
struct LinkTarget { Shell* shell; Page page; };
struct CardTarget { Shell* shell; std::string title; std::string artist; };
// 均衡器预设（完整定义见 kEqPresets），Shell 的载荷容器只存指针。
struct EqPreset;
// 歌单页工具栏按钮：动作编号 + Shell 指针（vgui 回调只有一个 user）。
struct PlaylistToolTarget { Shell* shell; int action; };
struct HotkeyTarget { Shell* shell; int action; };
// 首页「最近播放」表格行：点一下即播放该曲。
struct HomeRecentTarget { Shell* shell; std::string path; };
void rebuild_content(Shell& shell);
float detail_list_row_height(vgui_widget* list);
void build_sidebar_into(vgui_widget* body, Shell& shell);
void fill_playlist_tracks(Shell& shell);
void on_mini_click(vgui_widget* widget, const vgui_event* event, void* user);
void on_mini_prev_click(vgui_widget* widget, const vgui_event* event, void* user);
void on_mini_next_click(vgui_widget* widget, const vgui_event* event, void* user);
void on_mini_toggle_click(vgui_widget* widget, const vgui_event* event, void* user);
void on_mini_close_click(vgui_widget* widget, const vgui_event* event, void* user);
void on_mini_seek_event(vgui_widget* widget, const vgui_event* event, void* user);
void open_smart_dialog(Shell& shell);
std::vector<std::string> playlist_display_paths(Shell& shell, const music::playback::Playlist& pl);
void restore_session(Shell& shell);
void clear_search_or_selection(Shell& shell);
void on_link_click(vgui_widget* w, const vgui_event* e, void* user);
void on_card_click(vgui_widget* w, const vgui_event* e, void* user);

// ---- 歌词页 ----
void enter_lyrics(Shell& shell);
void leave_lyrics(Shell& shell);
void on_lyrics_entry_click(vgui_widget* w, const vgui_event* e, void* user);
void build_lyrics_layout(vgui_context* ui, Shell& shell);
void update_lyrics(Shell& shell, const music::audio::Snapshot& snap);
constexpr float kLyricRowH = 46.0f;

void apply_theme(vgui_context* ui)
{
	vgui_theme theme = {};
	theme.text = kText;
	theme.panel_bg = kBackground;
	theme.panel_border = kBorder;
	theme.button_bg = pick(0xFF1B2130, 0xFFE8EDF6);
	theme.button_hover = pick(0xFF242C3E, 0xFFDDE4F0);
	theme.button_active = pick(0xFF2C3548, 0xFFD2DBEB);
	theme.button_border = kBorder;
	theme.accent = kAccent;
	theme.accent_hover = pick(0xFF6BA1FF, 0xFF4A86F5);
	theme.track = pick(0xFF2A3242, 0xFFD8DFEC);
	theme.edit_bg = pick(0xFF10141C, 0xFFFFFFFF);
	theme.edit_selection = pick(0x804C8DFF, 0x802F6FED);
	theme.scrollbar = pick(0xFF3A4357, 0xFFC3CBDA);
	theme.scrollbar_hover = pick(0xFF4B566D, 0xFFAEB8C9);
	theme.disabled = pick(0xFF8A93A6, 0xFF9AA4B8);
	theme.checkmark = kWhite;
	theme.switch_thumb = kWhite;
	theme.list_bg = pick(0xFF111621, 0xFFFFFFFF);
	theme.list_border = kBorder;
	theme.row_text = kText;
	theme.row_hover = pick(0xFF1E2532, 0xFFEAF0FA);
	theme.row_selected = kSelection;
	// 浅色主题的选中行是浅蓝底，白字会看不见，改用正文色。
	theme.row_selected_text = pick(kWhite, kText);
	theme.tree_guide = kBorder;
	theme.menu_bg = pick(0xFF171C26, 0xFFFFFFFF);
	theme.menu_border = kBorder;
	theme.menu_hover = pick(0xFF242C3E, 0xFFEAF0FA);
	theme.menu_disabled_text = pick(0xFF6C7689, 0xFF9AA4B8);
	theme.tooltip_bg = pick(0xFF171C26, 0xFFFFFFFF);
	theme.tooltip_border = kBorder;
	theme.tooltip_text = kText;
	theme.modal_backdrop = pick(0xB0000000, 0x66000000);
	theme.modal_bg = pick(0xFF171C26, 0xFFFFFFFF);
	theme.modal_border = kBorder;
	theme.modal_danger = 0xFFE35656;
	theme.toast_bg = pick(0xFF171C26, 0xFFFFFFFF);
	theme.toast_border = kBorder;
	theme.toast_text = kText;
	theme.toast_info = kAccent;
	theme.toast_success = 0xFF4CC38A;
	theme.toast_warning = 0xFFE0A23E;
	theme.toast_error = 0xFFE35656;
	vgui_context_set_theme(ui, &theme);
}

// i18n：把面向用户的文案翻成当前语言。text 为 nullptr 时原样返回。
// 图标字形（emoji / "词" / "均" 单字）与歌名等数据不在译文表里，
// vgui_translate 查不到会原样返回 key，因此无需在这里甄别。
static const char* L10N(vgui_widget* parent, const char* text)
{
	if (!text)
		return text;
	return music::i18n::tr(vgui_widget_get_context(parent), text);
}

vgui_widget* add_label(vgui_widget* parent, const char* text, float size, vgui_color color)
{
	vgui_widget* label = vgui_widget_add(parent, VGUI_LABEL, L10N(parent, text));
	vgui_widget_set_font_size(label, size);
	vgui_widget_set_text_color(label, color);
	return label;
}

// 主操作按钮：强调色填充 + 白字。
vgui_widget* add_primary_button(vgui_widget* parent, const char* text,
	vgui_event_fn fn, void* user)
{
	vgui_widget* button = vgui_widget_add(parent, VGUI_BUTTON, L10N(parent, text));
	vgui_widget_set_size(button, 0.0f, 32.0f);
	vgui_widget_set_rounding(button, 8.0f);
	vgui_widget_set_background(button, kAccent);
	vgui_widget_set_text_color(button, kWhite);
	vgui_widget_on_event(button, fn, user);
	return button;
}

// 描边按钮（透明底 + 强调色边框/文字）。
vgui_widget* add_outlined_button(vgui_widget* parent, const char* text,
	vgui_event_fn fn, void* user)
{
	vgui_widget* button = vgui_widget_add(parent, VGUI_BUTTON, L10N(parent, text));
	vgui_widget_set_size(button, 0.0f, 34.0f);
	vgui_widget_set_rounding(button, 8.0f);
	vgui_widget_set_background(button, kTransparent);
	vgui_widget_set_border(button, kAccent, 1.0f);
	vgui_widget_set_text_color(button, kAccent);
	vgui_widget_on_event(button, fn, user);
	return button;
}

vgui_widget* add_link_button(vgui_widget* parent, const char* text,
	vgui_event_fn fn, void* user)
{
	vgui_widget* button = vgui_widget_add(parent, VGUI_BUTTON, L10N(parent, text));
	vgui_widget_set_size(button, 0.0f, 28.0f);
	// BUTTON 的 bg=0 会回退到 theme.button_bg（带框），必须用 alpha=0 的非零色。
	vgui_widget_set_background(button, kInvisible);
	vgui_widget_set_border(button, kInvisible, 0.0f);
	vgui_widget_set_text_color(button, kAccent);
	vgui_widget_on_event(button, fn, user);
	return button;
}

// 纯布局容器：去掉 vgui 默认给 PANEL 加的底色与边框。
void make_flat(vgui_widget* panel)
{
	vgui_widget_set_background(panel, kTransparent);
	vgui_widget_set_border(panel, kTransparent, 0.0f);
}

vgui_widget* add_section_label(vgui_widget* parent, const char* text)
{
	vgui_widget* label = add_label(parent, text, 12.0f, kMuted);
	vgui_widget_set_margin(label, 0.0f, 8.0f, 4.0f, 0.0f);
	return label;
}

// 设置行右侧的当前值。字体里的句点在 12–16px 只落下一个覆盖不足的
// 像素，读起来像空格；这里自绘文字并沿基线补一个矢量圆点，同时用
// 正文色提高对比度，滑杆拖动时数字位置也不随字宽跳动。
// text 指向 Shell 的 shown_* 缓存：回调每帧读取，缓存寿命长于设置页。
constexpr float kValueFontSize = 14.0f;

void draw_value_readout(vgui_widget* widget, ovg_ctx_cb* cb, rvg_t* vg,
	float x, float y, float w, float h, float dt, void* user)
{
	(void)dt;
	const auto* text = static_cast<const std::string*>(user);
	if (!cb || !vg || !widget || !text || text->empty() || w <= 1.0f)
		return;
	// 滚动容器把视口外的行裁成 0 尺寸 scissor；这组数值在设置页底部，
	// 不提前返回时文字会漏到卡片外面。
	int view[4] = { 0, 0, 0, 0 };
	if (cb->get_clip_rect)
	{
		cb->get_clip_rect(vg, view);
		if (view[2] == 0 || view[3] == 0)
			return;
	}
	vgui_custom_draw_text_sized(widget, cb, vg, text->c_str(),
		x, y, w, h, kText, 1.0f, 0.5f, kValueFontSize);
	const std::size_t dot = text->find('.');
	if (dot == std::string::npos)
		return;
	// 去掉句点再量一次，差值是句点字宽；前缀宽度定位它在行内的位置。
	std::string without = *text;
	without.erase(dot, 1);
	const float full_w = vgui_widget_measure_text_sized(widget,
		text->c_str(), kValueFontSize);
	const float without_w = vgui_widget_measure_text_sized(widget,
		without.c_str(), kValueFontSize);
	const float prefix_w = vgui_widget_measure_text_sized(widget,
		text->substr(0, dot).c_str(), kValueFontSize);
	const float line_h = vgui_widget_get_line_height_sized(widget,
		kValueFontSize);
	const float left = x + w - full_w;
	const float cx = left + prefix_w + (full_w - without_w) * 0.5f;
	// 句点贴基线：圆心 = 基线 - 半径。0.755 是 YaHei 的字形上升比例。
	const float radius = 1.3f;
	const float baseline = y + (h - line_h) * 0.5f + line_h * 0.755f;
	cb->new_path(vg);
	cb->circle(vg, cx, baseline - radius, radius);
	cb->set_source_color(vg, kText);
	cb->fill(vg);
}

vgui_widget* add_value_label(vgui_widget* parent, std::string* text, float width)
{
	vgui_widget* label = vgui_widget_add(parent, VGUI_CUSTOM, nullptr);
	make_flat(label);
	vgui_widget_set_font_size(label, kValueFontSize);
	vgui_widget_set_size(label, width, 20.0f);
	vgui_widget_set_input_enabled(label, 0);
	vgui_widget_set_a11y_role(label, VGUI_A11Y_ROLE_LABEL);
	vgui_widget_set_text(label, text->c_str());
	vgui_custom_set_draw(label, draw_value_readout, text);
	return label;
}

// 一行导航 = PANEL(行布局) + 图标 + 文本。
// 子控件关闭输入，让点击直接命中 PANEL（否则 hit-test 会停在 LABEL 上）。
NavRow add_nav_row(vgui_widget* parent, const char* text, const char* glyph,
	vgui_color text_color, vgui_color icon_color)
{
	NavRow r;
	r.text_base = text_color;
	r.icon_base = icon_color;
	r.row = vgui_widget_add(parent, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(r.row, VGUI_LAYOUT_ROW);
	vgui_widget_set_align_items(r.row, VGUI_ALIGN_CENTER);
	vgui_widget_set_size(r.row, 0.0f, 36.0f);
	vgui_widget_set_rounding(r.row, 8.0f);
	vgui_widget_set_padding(r.row, 12.0f, 0.0f, 12.0f, 0.0f);
	vgui_widget_set_gap(r.row, 10.0f);
	// PANEL 默认带 theme.panel_bg / 边框；清掉才是设计稿里的无框行。
	vgui_widget_set_background(r.row, kTransparent);
	vgui_widget_set_border(r.row, kTransparent, 0.0f);

	// 图标字形占满 18px 槽位，各行文本缩进一致。
	r.icon = add_label(r.row, glyph, 16.0f, icon_color);
	vgui_widget_set_size(r.icon, 18.0f, 0.0f);
	vgui_widget_set_text_align(r.icon, 0.5f, 0.5f);
	vgui_widget_set_input_enabled(r.icon, 0);

	r.label = add_label(r.row, text, 14.0f, text_color);
	vgui_widget_set_grow(r.label, 1.0f);
	vgui_widget_set_text_align(r.label, 0.0f, 0.5f);
	vgui_widget_set_input_enabled(r.label, 0);
	return r;
}

std::string to_lower(std::string s)
{
	for (char& c : s)
		c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	return s;
}

// 格式展示名：".flac" → "FLAC"；空串原样返回（旧数据缺 format 时不悬空）。
std::string format_label(const std::string& format)
{
	std::string out = format;
	if (!out.empty() && out.front() == '.')
		out.erase(0, 1);
	for (char& c : out)
		c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
	return out;
}

// 行副标题尾部统一追加：格式（有则加，如 " · FLAC"）与文件缺失标记。
// 队列/歌单详情（display_detail）与歌曲/专辑/搜索（add_song_row）共用，
// 保证同一首曲目在所有页面后缀口径一致。
std::string track_detail_suffix(const music::library::Track& t, std::string detail)
{
	if (const std::string fmt = format_label(t.format); !fmt.empty())
		detail += " · " + fmt;
	if (t.missing)
		detail += " · 文件缺失";
	return detail;
}

// 音频参数摘要（「歌曲信息」展示用）：P2 输出信息展示。参数缺失的段跳过。
std::string audio_info_text(const music::library::Track& t)
{
	std::string out;
	if (t.sample_rate > 0)
	{
		char buf[32];
		std::snprintf(buf, sizeof(buf), "%.1f kHz", t.sample_rate / 1000.0);
		out += buf;
	}
	if (t.channels > 0)
	{
		if (!out.empty())
			out += " · ";
		out += t.channels == 1 ? "单声道"
			: t.channels == 2 ? "立体声"
			: std::to_string(t.channels) + TZ(" 声道");
	}
	if (t.bitrate > 0)
	{
		if (!out.empty())
			out += " · ";
		out += std::to_string(t.bitrate) + " kbps";
	}
	return out;
}

std::string greeting_now()
{
	std::time_t t = std::time(nullptr);
	std::tm lt_buf{};
#ifdef _WIN32
	localtime_s(&lt_buf, &t);
#else
	localtime_r(&t, &lt_buf);
#endif
	const int h = lt_buf.tm_hour;
	if (h < 6)  return "凌晨好";
	if (h < 12) return "早上好";
	if (h < 14) return "中午好";
	if (h < 18) return "下午好";
	return "晚上好";
}

// 右键菜单作用的曲目。队列行有真实路径，demo 行没有；菜单项据此启用/禁用。
struct MenuTarget
{
	std::string title;
	std::string detail;                    // 艺术家 · 专辑
	std::string path;                      // UTF-8；空表示示例数据
	std::size_t queue_index = static_cast<std::size_t>(-1);
	std::size_t playlist_index = static_cast<std::size_t>(-1);
	// 多选批量动作（paths.size() > 1 时生效；indices 升序供批量移除用）。
	std::vector<std::string> paths;
	std::vector<std::size_t> queue_indices;
	std::vector<std::size_t> playlist_indices;
};

// 设置页桌面歌词配色控件的回调载荷。每行持有一个按需创建的 vgui 拾色器，
// 随设置页重建回收（拾色器自身的弹窗控件也一并销毁）。
struct Shell;
struct DlColorRow
{
	Shell* shell = nullptr;
	int which = 0;                 // 0=歌词色 1=描边色 2=文本底色 3=阴影色
	vgui_widget* swatch = nullptr;
	vgui_widget* value = nullptr;
	vgui_editor_color_picker* picker = nullptr;
};

struct PlayerBarLayout {
	vgui_widget* frame = nullptr;
	vgui_widget* row = nullptr;
	vgui_widget* left = nullptr;
	vgui_widget* cover = nullptr;
	vgui_widget* info = nullptr;
	vgui_widget* center = nullptr;
	vgui_widget* controls = nullptr;
	vgui_widget* progress = nullptr;
	vgui_widget* volume_box = nullptr;
	float width = 0.0f;
};

constexpr bool kMainWindowVsync = true;

// 播放中的主窗口重绘上限。普通页面 30fps 已足够；歌词页只有逐字歌词
//（增强 LRC/KRC）或流光配色需要 60fps，频谱/普通 LRC/纯音乐按 30fps。
constexpr Uint64 kMainPlaybackIntervalMs = 33;
constexpr Uint64 kMainLyricsPageIntervalMs = 16;

// 搜索框保持焦点时，vgui 只为编辑光标的闪烁持续请求帧。窗口在前台时
// 按这个间隔出帧，光标仍能看出闪动；退到后台则完全停帧，等输入再醒。
constexpr Uint64 kIdleCaretIntervalMs = 250;

enum class GpuFrameTrialStatus { Unavailable, Default, Single, Recovery, Failed };

GpuFrameTrialStatus configure_gpu_frame_trial(SDL_GPUDevice* device, bool vsync, bool trial)
{
	const char* driver = SDL_GetGPUDeviceDriver(device);
	if (!vsync || !driver || std::strcmp(driver, "vulkan") != 0)
	{
		if (trial)
			std::printf("[render] frames-in-flight: default (ineligible: %s, VSYNC=%d)\n",
				driver ? driver : "unknown", vsync);
		return GpuFrameTrialStatus::Unavailable;
	}
	const char* recover = SDL_getenv("MUSIC_GPU_DEFAULT_FRAMES");
	if (recover && std::strcmp(recover, "1") == 0)
	{
		std::printf("[render] frames-in-flight: 2 (recovery, Vulkan/VSYNC)\n");
		return GpuFrameTrialStatus::Recovery;
	}
	if (!trial)
	{
		std::printf("[render] frames-in-flight: 2 (default, Vulkan/VSYNC)\n");
		return GpuFrameTrialStatus::Default;
	}
	// 首个窗口尚未 claim；固定 SDL Vulkan 不会为这次调用重建交换链。
	if (SDL_SetGPUAllowedFramesInFlight(device, 1))
	{
		std::printf("[render] frames-in-flight: 1 (trial, Vulkan/VSYNC)\n");
		return GpuFrameTrialStatus::Single;
	}
	std::fprintf(stderr, "[render] frames-in-flight: default (trial failed: %s)\n", SDL_GetError());
	return GpuFrameTrialStatus::Failed;
}

struct Shell {
	music::audio::AudioEngine* audio = nullptr;
	vgui_context* ui = nullptr;          // 供主题切换重建整棵 UI 用
	os_window* main_window = nullptr;    // 主窗口，按需渲染时主动请求重绘
	bool dark = true;
	int theme_index = 0;   // kThemes 下标（外观卡片按钮 + Ctrl+T 循环）
	// 主题按钮回调载荷，随设置页重建回收。
	std::vector<std::unique_ptr<std::pair<Shell*, int>>> theme_targets;
	int hotkey_capture_action = -1;   // >=0 表示正在为第 N 个动作录制组合键
	std::vector<std::unique_ptr<HotkeyTarget>> hotkey_targets;
	// 语言按钮回调载荷，随设置页重建回收。
	std::vector<std::unique_ptr<std::pair<Shell*, int>>> language_targets;
	bool pending_ui_rebuild = false;     // 延迟到下一帧重建，避免在事件回调里销毁控件
	bool pending_content_rebuild = false; // 只重建内容区（歌单/收藏等数据变化后）

	// 播放栏按钮：*_button 是 PANEL 点击区，*_icon 是其中的 VGUI_IMAGE。
	vgui_widget* play_button = nullptr;
	vgui_widget* play_icon = nullptr;
	vgui_widget* shuffle_icon = nullptr;
	vgui_widget* repeat_icon = nullptr;
	vgui_widget* now_playing = nullptr;
	vgui_widget* status = nullptr;
	vgui_widget* seek = nullptr;
	vgui_widget* time_cur = nullptr;     // 进度条左侧：当前时间
	vgui_widget* time_total = nullptr;   // 进度条右侧：总时长
	vgui_widget* volume = nullptr;
	vgui_widget* volume_icon = nullptr;  // 随音量档位切换的文本图标
	vgui_widget* prev_button = nullptr;
	vgui_widget* next_button = nullptr;
	vgui_widget* shuffle_button = nullptr;
	vgui_widget* repeat_button = nullptr;
	vgui_widget* repeat_badge = nullptr;   // 单曲循环时亮起的「1」角标
	PlayerBarLayout player_bar;

	vgui_widget* content = nullptr;
	vgui_widget* search_edit = nullptr;
	vgui_widget* search_hint = nullptr;
	vgui_widget* search_list = nullptr;
	bool pending_search_refresh = false;
	bool search_focused = false;          // 整页重建时恢复搜索框焦点
	bool focus_search_after_build = false; // Ctrl+F 从其它页跳转后聚焦
	std::string search_query;
	std::string search_raw;      // 用户原始输入（保留大小写，用于「搜索 X」提示）
	// 搜索防抖：输入框每敲一个字符都重建整张曲目列表（几千行）太浪费，
	// 因此先记到 search_pending，停顿 150ms 或按回车才真正应用。
	std::string search_pending;
	std::string search_pending_raw;   // 保留原始大小写，用于结果提示
	Uint64 search_pending_at = 0;
	int song_sort_mode = 0;   // 歌曲页排序：0 专辑(默认序)/1 标题/2 艺术家/3 时长/4 年份/5 播放次数/6 最近添加
	Page current_page = Page::Home;
	Uint64 page_fade_start = 0;   // 页面切换淡入起点（0 = 未在播；见 switch_page）
	NavRow nav_rows[kNavCount] = {};
	// 侧边栏里非导航的附加行（我的歌单、新建歌单），只为让它们也能响应悬停。
	std::vector<NavRow> extra_rows;

	// 程序化字形纹理（创建一次，跨页面切换复用，不随控件销毁）。
	// 侧边栏图标全部走文本字形，这里只剩播放栏/歌词页用到的图标。
	vgui_texture* icon_shuffle = nullptr;
	vgui_texture* icon_prev = nullptr;
	vgui_texture* icon_play = nullptr;
	vgui_texture* icon_pause = nullptr;
	vgui_texture* icon_next = nullptr;
	vgui_texture* icon_repeat = nullptr;

	// 专辑封面纹理：由 CPU 缩略图创建，按缓存文件名复用，跨页面/主题重建保留。
	// 256×256 RGBA 每张占 256 KiB，几千首的曲库若全量常驻会吃掉几百 MB 显存，
	// 所以带 LRU 上限：每次重建内容区递增 epoch，重建结束时回收「本轮没用到」
	// 且不属于播放栏的旧纹理。
	struct CoverTex
	{
		vgui_texture* tex = nullptr;
		std::uint64_t used = 0;   // 递增时钟，越小越久没用
		std::uint64_t epoch = 0;  // 最近一次被请求时的重建轮次
	};
	std::unordered_map<std::string, CoverTex> cover_textures;
	std::uint64_t cover_clock = 0;
	std::uint64_t cover_epoch = 0;
	std::string pinned_cover;       // 播放栏正在显示的 key，任何情况下都不回收
	std::size_t cover_evicted = 0;  // 累计回收张数（设置页展示）
	std::size_t cover_live = 0;     // 上次重建收尾后的实际张数（设置页展示）
	vgui_texture* cover_placeholder = nullptr; // 无封面时的 ♪ 纹理
	vgui_widget* player_cover = nullptr;      // 播放栏 52×52 的 VGUI_IMAGE
	vgui_widget* player_note = nullptr;       // 无封面时的 ♪ 文本占位（字体渲染）

	// 队列页专用控件（非队列页时置空，避免悬空引用）。
	vgui_widget* empty_card = nullptr;
	vgui_widget* queue_panel = nullptr;
	vgui_widget* queue_count = nullptr;
	vgui_widget* song_list = nullptr;
	// 队列页历史区（当前之前的已播放段）：控件与重填缓存（键 = 队列版本 + 当前下标）。
	vgui_widget* queue_history_panel = nullptr;
	vgui_widget* queue_history_list = nullptr;
	vgui_widget* queue_history_label = nullptr;
	bool queue_history_expanded = false;   // 历史区默认折叠（进队列页重置）
	std::pair<std::uint64_t, std::size_t> shown_history_key = { 0, 0 };
	bool shown_history_valid = false;

	// 右键菜单不挂在 root 下，清空 root 时不会被一起销毁，
	// 必须自己持有并显式销毁，否则切主题后旧菜单仍在（旧配色）。
	vgui_widget* track_menu = nullptr;
	MenuTarget menu_target;

	music::playback::PlayQueue queue;
	std::vector<std::string> pending_paths;

	// 曲库服务（M3）：跨页面/主题重建持久存在，不随控件销毁而丢失。
	music::library::LibraryService library;
	// 当前歌曲页可见曲目（过滤后）的 track id 列表，按列表显示顺序排列。
	// 搜索分组时列表里还会夹着「专辑 · X（N 首）」标题行，那些不进本表 ——
	// 播放队列因此与 song_view 逐项对齐（见 replace_queue_with_library）。
	std::vector<std::uint64_t> song_view;

	// 专辑页当前已铺开的卡片数。上万首的曲库会有上千张专辑，一次全建要
	// 0.7 秒以上（每张卡 4 个控件 + 文本测量），所以分批铺：首屏一批，
	// 底部「显示更多」再加一批。切回专辑页时重置（见 switch_page）。
	std::size_t album_limit = 120;
	// 正在查看详情的专辑（标题 + 专辑艺术家）。非空时专辑页显示该专辑的
	// 曲目列表而不是网格；切到别的页面会清空。
	std::string album_detail_title;
	std::string album_detail_artist;
	// 专辑卡的回调载荷。vgui 只管裸指针不负责释放，卡片随内容区一起销毁，
	// 所以由 Shell 持有，重建前统一清空（否则每次切页都漏一批）。
	std::vector<std::unique_ptr<CardTarget>> album_card_targets;
	// 专辑页按艺术家/年份筛选（空/0 = 全部）。选项每轮从曲库聚合填出，
	// 筛选按钮在「全部 → 各选项…」之间循环；筛选仅会话内生效。
	std::string album_filter_artist;
	int album_filter_year = 0;
	std::vector<std::string> album_artist_options;
	std::vector<int> album_year_options;

	// 艺术家页：列表视图每行存 artist_view 下标 + 1；详情非空时显示该艺术家
	// 的热门歌曲、专辑与全部歌曲（切页或搜索词变化会清空）。
	std::vector<std::string> artist_view;
	std::string artist_detail_name;

	// ---- 均衡器（十段图形 EQ） ----
	// eq 是工作副本：UI 改动写这里，经 apply_eq 同步到 store 与引擎。
	// 增益标签用 shown_* 文本缓存避免逐帧重设（滑杆拖动时每帧回调）。
	music::audio::EqSettings eq;
	vgui_widget* eq_band_sliders[music::audio::kEqBands] = {};
	vgui_widget* eq_gain_labels[music::audio::kEqBands] = {};
	vgui_widget* eq_preamp_slider = nullptr;
	vgui_widget* eq_preamp_label = nullptr;
	vgui_widget* eq_status_label = nullptr;   // 「当前生效 / 已关闭」提示行
	std::array<std::string, music::audio::kEqBands> shown_eq_gain;
	std::string shown_eq_preamp;
	// 预设按钮的回调载荷（Shell* + 预设指针），随设置页重建回收。
	std::vector<std::unique_ptr<std::pair<Shell*, const EqPreset*>>>
		eq_preset_targets;

	// ---- 均衡器弹出对话框（竖排滑杆 + 数值编辑框）----
	// 对话框预设载荷独立持有，不随设置页重建回收。
	// 对话框是游离面板，只创建一次、经 modal 显示，生命周期独立于设置页。
	// ---- 标签编辑对话框（游离面板，只建一次，与均衡器对话框同模式）----
	vgui_widget* tag_dialog = nullptr;
	vgui_widget* tag_edits[8] = {};   // 标题/艺术家/专辑/专辑艺术家/流派/年份/音轨号/碟号
	std::uint64_t tag_edit_id = 0;
	std::string tag_cover_path;      // 待设置的封面图片（空=不换）
	bool tag_cover_clear = false;    // true=移除内嵌封面
	vgui_widget* tag_cover_label = nullptr;

	// ---- 智能歌单新建对话框（游离面板，只建一次）----
	vgui_widget* smart_dialog = nullptr;
	vgui_widget* smart_name_edit = nullptr;
	vgui_widget* smart_text_edit = nullptr;
	vgui_widget* smart_number_edit = nullptr;
	vgui_widget* smart_kind_label = nullptr;
	vgui_widget* smart_kind_hint = nullptr;
	int smart_kind = 0;

	vgui_widget* eq_dialog = nullptr;
	vgui_widget* eq_dialog_enable = nullptr;         // 启用开关
	vgui_widget* eq_dialog_preamp_slider = nullptr;  // 竖直滑杆
	vgui_widget* eq_dialog_preamp_edit = nullptr;    // 底端数值框
	vgui_widget* eq_dialog_band_sliders[music::audio::kEqBands] = {};
	vgui_widget* eq_dialog_band_edits[music::audio::kEqBands] = {};
	std::array<std::string, music::audio::kEqBands> eq_dialog_shown_band;
	std::string eq_dialog_shown_preamp;
	// 数值框回调载荷：Shell* + 频段序号（-1 = 前级）。
	std::vector<std::unique_ptr<std::pair<Shell*, int>>> eq_dialog_edit_targets;
	std::vector<std::unique_ptr<std::pair<Shell*, const EqPreset*>>>
		eq_dialog_preset_targets;
	// 播放器栏均衡器入口按钮。
	vgui_widget* eq_launcher_button = nullptr;
	vgui_widget* eq_launcher_icon = nullptr;
	vgui_widget* speed_button = nullptr;
	vgui_widget* speed_label = nullptr;
	int playback_speed_pct = 100;
	vgui_widget* mini_button = nullptr;
	// ---- 迷你播放器（独立 SDL 窗口 + 独立 vgui_context，控件不随主界面重建）----
	void* mini_host = nullptr;    // VguiHost::Impl*（仅创建转发用）
	bool (*mini_create_fn)(Shell*) = nullptr;   // 懒创建迷你窗口（播放栏按钮回调转交）
	os_window* mini_window = nullptr;
	vgui_context* mini_ui = nullptr;
	rvg_t* mini_canvas = nullptr;
	bool mini_visible = false;
	bool mini_seek_dragging = false;
	vgui_widget* mini_title = nullptr;
	vgui_widget* mini_artist = nullptr;
	vgui_widget* mini_time = nullptr;
	vgui_widget* mini_seek = nullptr;
	vgui_widget* mini_play_label = nullptr;
	Uint64 mini_last_ms = 0;
	std::string mini_shown_title;
	bool mini_shown_playing = false;
	// 设置页内层滚动面板与其滚动位置：点预设会整页重建，不保存的话
	// 视口会跳回顶部，用户得重新滚下来。
	vgui_widget* settings_scroll = nullptr;
	float settings_scroll_y = 0.0f;

	// ---- 交叉淡化（自动切歌平滑过渡）----
	// crossfade 是工作副本（同 eq）：UI 改动写这里，经 apply_crossfade
	// 同步到 store 与引擎。engine_next_path 记录最近推给引擎的下一首，
	// 用于避免逐帧重推；last_advance_seq 记住引擎已处理到的自动切歌
	// 序号，变化即代表引擎已无缝切到下一首。
	music::playback::CrossfadeSettings crossfade;
	std::string engine_next_path;
	std::uint64_t engine_next_target_id = 0;
	std::uint64_t last_advance_seq = 0;
	std::uint64_t last_play_request_id = 0;
	std::uint64_t pending_priority_start = 0;
	std::string pending_priority_path;
	vgui_widget* crossfade_sec_slider = nullptr;
	vgui_widget* crossfade_sec_label = nullptr;
	std::string shown_crossfade_sec;

	// ---- MIDI 调音（实验）----
	// midi_tuning 是工作副本，改动经 apply_midi_tuning 写回 store（内存）
	// 并推送给播放引擎；控件指针随设置页重建，reset_ui_refs 统一置空。
	music::audio::MidiTuningSettings midi_tuning;
	vgui_widget* midi_family_buttons[music::audio::kTimbreFamilyCount] = {};
	vgui_widget* midi_scale_buttons[3] = {};
	vgui_widget* midi_param_sliders[music::audio::kVoiceParamCount] = {};
	vgui_widget* midi_param_labels[music::audio::kVoiceParamCount] = {};
	std::array<std::string, music::audio::kVoiceParamCount> shown_midi_param;
	std::string shown_midi_a4;
	std::string shown_midi_gain;
	vgui_widget* midi_a4_label = nullptr;
	vgui_widget* midi_gain_label = nullptr;

	// ---- 睡眠定时（设置页·播放卡片）----
	vgui_widget* sleep_time_label = nullptr;
	std::string shown_sleep_text;   // 剩余时间标签的差量刷新缓存
	bool sleep_timer_on = false;
	Uint64 sleep_deadline = 0;      // SDL_GetTicks 基准
	int sleep_minutes = 30;
	// A-B 循环（学习/练习场景）：Alt+A/B 设置起止点，Alt+X 清除；只对当前播放周期有效。
	double ab_a_ms = -1.0;
	double ab_b_ms = -1.0;
	std::uint64_t ab_playback_id = 0;

	// 外观：减少动画（vgui 悬停/勾选过渡近似直通）。会话内生效。
	bool reduce_animations = false;
	GpuFrameTrialStatus gpu_frame_trial_status = GpuFrameTrialStatus::Unavailable;
	// 多显卡机器优先使用低功耗（集成）GPU；仅启动创建 GPU 设备前读取。
	bool gpu_prefer_low_power = false;

	// ReplayGain（P1）：响度归一开关（随 playback.json 持久化）。
	bool rg_enabled = false;
	// 最小化到托盘（随 playback.json 持久化）：最小化按钮改为隐藏窗口。
	bool minimize_to_tray = false;
	// 歌词频谱「中央对称」样式（低频居中、中间高两边低）。
	bool spectrum_centered = false;
	// 歌词频谱「流光变换」配色（色相随位置与时间流动）。
	bool spectrum_flow = false;

	// ---- 系统集成（M6）----
	bool sleep_guard_active = false;   // 播放中阻止系统休眠（状态变化才调 API）

	// ---- SMTC 系统媒体面板（M6）：懒初始化（无头测试不注册）----
	SmtcBridge smtc;
	bool smtc_ready = false;
	std::string smtc_track_sig;    // 标题/状态签名，变化才推面板
	bool smtc_playing = false;
	Uint64 smtc_pos_at = 0;        // 进度节流（每秒一次）

	// ---- 歌词页（全屏沉浸式，参考酷我音乐）----
	// 数据只按曲目路径缓存一份；切歌（含交叉淡化转正）时重新读歌词。
	// 控件随整棵 UI 重建，reset_ui_refs 会把下列指针全部置空并置
	// lyrics_rows_dirty，由下一帧 update_lyrics 重新铺行。
	Page lyrics_return_page = Page::Home;
	vgui_texture* icon_back = nullptr;
	vgui_widget* lyrics_scroll = nullptr;
	vgui_widget* lyrics_top_pad = nullptr;
	vgui_widget* lyrics_bottom_pad = nullptr;
	vgui_widget* lyrics_hint = nullptr;
	vgui_widget* lyrics_cover = nullptr;
	vgui_widget* lyrics_cover_ring = nullptr;   // 自绘封面容器（外圈频谱放射条）
	vgui_widget* lyrics_note = nullptr;   // 无封面时的 ♪ 文本占位（字体渲染）
	vgui_widget* lyrics_title = nullptr;
	vgui_widget* lyrics_artist = nullptr;
	vgui_widget* lyrics_album = nullptr;
	vgui_widget* lyrics_source = nullptr;
	vgui_widget* lyrics_action = nullptr;
	std::vector<vgui_widget*> lyrics_labels;
	// 每行的卡拉 OK 绘制状态：底字颜色 + 已播放比例。行控件是
	// VGUI_CUSTOM，draw_lyric_row 按 progress 裁切覆盖进度色。
	struct LyricRow {
		std::string text;
		vgui_color base_color = 0xFFFFFFFF;
		vgui_color karaoke_color = 0xFFFFFFFF;
		music::library::LyricProgress progress;
		bool karaoke = false;
		bool rtl = false;
	};
	std::vector<std::unique_ptr<LyricRow>> lyrics_rows;
	// 每行点击载荷（跳转到对应时间），随歌词行重建回收。
	struct LyricTarget { Shell* shell; std::size_t index; std::uint64_t revision; };
	std::vector<std::unique_ptr<LyricTarget>> lyrics_targets;
	music::library::Lyrics lyrics;
	std::future<music::library::Lyrics> lyrics_job;
	std::uint64_t lyrics_job_revision = 0;
	bool lyrics_ready = false;
	std::uint64_t lyrics_revision = 0;
	std::string lyrics_path;
	std::size_t lyrics_active = music::library::Lyrics::npos;
	bool lyrics_leading = true;   // 当前位置在第一行时间戳之前
	bool lyrics_rows_dirty = true;
	float lyrics_view_h = 0.0f;
	float lyrics_scroll_current = 0.0f;
	float lyrics_plain_scroll_x = 0.0f;
	float lyrics_plain_scroll_y = 0.0f;
	bool lyrics_scroll_programmatic = false;
	Uint64 lyrics_follow_at = 0;      // 用户手动滚动后的「恢复跟随」时刻
	std::string shown_lyrics_title;
	std::string shown_lyrics_artist;
	std::string shown_lyrics_album;
	std::string shown_lyrics_source;
	std::string shown_lyrics_cover;
	vgui_widget* lyrics_backdrop = nullptr;    // 封面模糊背景（自绘）
	vgui_widget* lyrics_offset_slider = nullptr;
	int lyrics_offset_ms = 0;                   // 用户校准偏移：正值 = 歌词提前（同 LRC [offset:]）
	std::string shown_lyrics_offset;

	// ---- 歌词页频谱（真实 FFT，UI 侧只做平滑/峰值保持）----
	vgui_widget* spectrum_widget = nullptr;
	std::array<float, music::audio::kSpectrumBands> spectrum_display{};
	std::array<float, music::audio::kSpectrumBands> spectrum_peaks{};

	// ---- 桌面歌词浮层（独立透明置顶窗口，生命周期由 Impl 持有）----
	DesktopLyrics* desktop_lyrics = nullptr;
	bool desktop_lyrics_on = false;
	bool desktop_lyrics_locked = true;
	// 外观：歌词色跟随主题，或使用独立歌词色/描边色/阴影色/文本底色。
	bool desktop_lyrics_follow_theme = true;
	std::uint32_t desktop_lyrics_color = 0xFF4C8DFF;
	std::uint32_t desktop_lyrics_stroke_color = 0xFF7FB8FF;
	float desktop_lyrics_stroke_width = 1.6f;
	std::uint32_t desktop_lyrics_shadow_color = 0x9E000000;
	float desktop_lyrics_shadow_x = 1.6f;
	float desktop_lyrics_shadow_y = 1.6f;
	std::uint32_t desktop_lyrics_base_color = 0xFFFFFFFF;
	// 数值行的值标签；设置页重建时重新绑定。
	vgui_widget* desktop_lyrics_stroke_width_label = nullptr;
	std::string shown_desktop_lyrics_stroke_width;
	vgui_widget* desktop_lyrics_shadow_x_label = nullptr;
	std::string shown_desktop_lyrics_shadow_x;
	vgui_widget* desktop_lyrics_shadow_y_label = nullptr;
	std::string shown_desktop_lyrics_shadow_y;
	// 设置页颜色行（含按需创建的拾色器句柄），随设置页重建回收。
	std::vector<std::unique_ptr<DlColorRow>> desktop_lyrics_color_rows;
	// 播放栏「词」按钮：用于同步开/关配色（重建后重新绑定）。
	vgui_widget* desktop_lyrics_button = nullptr;
	vgui_widget* desktop_lyrics_icon = nullptr;

	// ---- M4：歌单 / 播放历史 / 播放现场 ----
	// 与 library.json 分开的 playback.json，跨页面与主题重建持久存在。
	music::playback::PlaybackStore store;
	std::uint64_t selected_playlist_id = 0;
	std::vector<std::uint64_t> playlist_view;       // 歌单页左侧可见 id
	std::vector<std::string> playlist_track_view;    // 歌单详情可见 path
	vgui_widget* playlist_list = nullptr;
	vgui_widget* playlist_tracks = nullptr;
	vgui_widget* playlist_name = nullptr;
	int playlist_dialog_action = 0;                // 见 on_playlist_dialog
	int library_dialog_action = 0;                 // 1=确认清空曲库 2=确认导入备份（on_library_dialog）
	std::string pending_import_dir;                // 待导入备份目录（UTF-8）
	vgui_widget* next_up = nullptr;                 // 队列页「下一首」预览
	std::string shown_next_up;
	// 启动时恢复的上次播放位置：等解码器真正进入 Playing 后再 seek。
	// 只有「按播放键继续」才 armed，手动双击/切歌不继承旧进度。
	double resume_seek_ms = -1.0;
	bool resume_seek_armed = false;
	// 冒烟测试不写用户数据文件，避免污染真实播放现场。
	bool persist_enabled = true;
	Uint64 last_session_save_at = 0;

	int seek_button = 0; // vgui 的按键编号；只有主键拖动可以提交。
	double pending_seek_ms = -1.0;
	Uint64 pending_seek_at = 0;
	std::uint64_t pending_seek_playback_id = 0;
	std::uint64_t seek_playback_id = 0;
	Uint64 seek_hold_until = 0;
	std::uint64_t seek_hold_playback_id = 0;
	double slider_duration_ms = -1.0;
	std::uint64_t slider_playback_id = 0;
	// 引擎下发的 PCM 已解码区间（0..1），进度条据此画解码进度矩形。
	std::vector<std::pair<double, double>> decode_ranges;
	music::audio::WaveformPreview waveform;
	std::uint64_t waveform_revision = 0;
	std::uint64_t shown_queue_revision = static_cast<std::uint64_t>(-1);
	std::size_t shown_current = music::playback::PlayQueue::npos;
	std::uint64_t last_ended_playback_id = 0;

	bool shuffle_on = false;
	music::playback::RepeatMode repeat_mode = music::playback::RepeatMode::Off;
	bool muted = false;
	float volume_before_mute = 0.8f;

	// 拖拽排序状态：0 无、1 队列、2 歌单详情。row_drag 回调里记录来源，
	// 释放时据此决定移动哪一个列表。
	int drag_kind = 0;
	std::size_t drag_index = music::playback::PlayQueue::npos;

	// 撤销（Ctrl+Z）：只记最近一次「移除」，可以原位放回。播放器里连续
	// 误删的概率很低，维护完整撤销栈的收益不抵复杂度。
	struct UndoAction {
		enum class Kind { None, QueueTrack, PlaylistTrack, Playlist, PlaylistClear };
		Kind kind = Kind::None;
		std::uint64_t playlist_id = 0;
		std::size_t index = 0;
		std::string path;
		std::string title;
		// 批量移除时的全部 (index, path)（升序）；非空表示一次撤销放回多条。
		std::vector<std::pair<std::size_t, std::string>> removed;
		music::playback::Playlist playlist;   // Kind::Playlist / PlaylistClear 的快照
	};
	UndoAction undo;

	std::string shown_title;
	std::string shown_status;
	std::string shown_time_cur;
	std::string shown_time_total;
	int shown_play_icon = -1;  // 0=播放三角, 1=暂停双竖条；避免逐帧重设纹理
	std::string shown_queue_count;
	std::string shown_cover;   // 播放栏当前封面 key，避免逐帧重设纹理
	std::string notice;
	Uint64 notice_until = 0;
	vgui_toast_id relocation_toast = 0;
};

// 封面纹理软上限：256×256 RGBA 每张 256 KiB，64 张约 16 MiB。
// 注意它只是「跨轮次」的回收阈值——本轮重建刚建出来的纹理还挂在活控件上，
// 无论多少都不能销毁（专辑页一次可能建几百张），那种情况只能靠切页回落。
constexpr std::size_t kMaxCoverTextures = 64;

// 缩略图 key → vgui 纹理。纹理属于 context，与控件树生命周期无关，
// 所以页面切换 / 主题重建都不需要重新创建。载入失败也记入 map（nullptr），
// 避免每次重建都重复读盘。
static vgui_texture* cover_texture(Shell& shell, const std::string& key)
{
	if (key.empty() || !shell.ui)
		return nullptr;
	const auto it = shell.cover_textures.find(key);
	if (it != shell.cover_textures.end())
	{
		// 命中即刷新 LRU 时间戳与所属轮次。
		it->second.used = ++shell.cover_clock;
		it->second.epoch = shell.cover_epoch;
		return it->second.tex;
	}

	vgui_texture* tex = nullptr;
	const music::library::RgbaImage img = shell.library.covers().load(key);
	if (!img.empty())
	{
		vgui_texture_desc desc = {};
		desc.width = img.width;
		desc.height = img.height;
		desc.stride = img.width * 4;
		desc.format = VGUI_TEXTURE_FORMAT_RGBA8;
		desc.pixels = img.pixels.data();
		tex = vgui_texture_create(shell.ui, &desc);
	}
	Shell::CoverTex entry;
	entry.tex = tex;
	entry.used = ++shell.cover_clock;
	entry.epoch = shell.cover_epoch;
	shell.cover_textures.emplace(key, entry);
	return tex;
}

// 重建结束后的安全点回收：此刻旧控件树已销毁，只有「本轮没请求过」的
// 纹理才确定没人引用。播放栏封面不在内容区、不参与重建，用 key 单独钉住，
// 否则它会被当成陈旧条目销毁，而 player_cover 仍指向它 → 悬空纹理。
static void trim_cover_textures(Shell& shell)
{
	if (shell.cover_textures.size() <= kMaxCoverTextures)
	{
		shell.cover_live = shell.cover_textures.size();
		return;
	}

	struct Candidate
	{
		std::uint64_t used;
		std::string key;
		bool empty_tex;   // 载入失败的占位条目，先清它们
	};
	std::vector<Candidate> candidates;
	candidates.reserve(shell.cover_textures.size());
	for (const auto& [key, entry] : shell.cover_textures)
	{
		if (entry.epoch == shell.cover_epoch)
			continue;   // 本轮刚用过，仍挂在活控件上
		if (!shell.pinned_cover.empty() && key == shell.pinned_cover)
			continue;
		candidates.push_back({ entry.used, key, entry.tex == nullptr });
	}
	std::sort(candidates.begin(), candidates.end(),
		[](const Candidate& a, const Candidate& b)
		{
			if (a.empty_tex != b.empty_tex)
				return a.empty_tex;
			return a.used < b.used;
		});

	for (const Candidate& candidate : candidates)
	{
		if (shell.cover_textures.size() <= kMaxCoverTextures)
			break;
		const auto it = shell.cover_textures.find(candidate.key);
		if (it == shell.cover_textures.end())
			continue;
		if (it->second.tex)
		{
			vgui_texture_destroy(it->second.tex);
			++shell.cover_evicted;
		}
		shell.cover_textures.erase(it);
	}
	shell.cover_live = shell.cover_textures.size();
}

// 创建一次全部字形纹理（白字 + alpha，运行时由 image tint 染色）。
// 纹理随进程生命周期存活，跨页面切换复用，不随控件销毁。
// 离屏烘焙的图标目标：随进程生命周期存活，但退出时必须显式销毁——
// 否则 Vulkan/验证层会报一批 VkImage 未释放（VG-ui 沉默不管理它们的
// 生命周期，vgui_texture 只是借用其颜色附件）。
static std::vector<vgui_render_target*> icon_targets;

static void destroy_icon_targets()
{
	for (auto* rt : icon_targets)
		vgui_render_target_destroy(rt);
	icon_targets.clear();
}

static void create_icons(Shell& shell, vgui_context* ui, ovg_ctx_cb* cb,
	vgpu_ctx_t* vgctx)
{
	// 图标改为离屏矢量烘焙（vgui_render_target）：矢量命令 → 离屏渲染 →
	// 纹理，48×48（2× 逻辑尺寸）覆盖 200% DPI，任意缩放锐利。
	// 烘焙目标随进程生命周期存活（与字形纹理同寿命）；失败回退 CPU 光栅化。
	// （icon_targets 已提升为文件级静态，见 destroy_icon_targets）
	auto bake = [&](IconKind kind) -> vgui_texture*
	{
		return bake_glyph_icon(ui, cb, vgctx, kind, icon_targets);
	};
	shell.icon_shuffle = bake(IconKind::Shuffle);
	shell.icon_prev = bake(IconKind::Prev);
	shell.icon_play = bake(IconKind::Play);
	shell.icon_pause = bake(IconKind::Pause);
	shell.icon_next = bake(IconKind::Next);
	shell.icon_repeat = bake(IconKind::Repeat);
	shell.icon_back = bake(IconKind::Back);
	// 静态烘焙用独立提交：等 GPU 空闲后再进首帧，确保首帧采样到已写
	// 完成的图标纹理（vgui_render_target.h 的时序要求）。
	vgpu_wait_idle(vgctx);
	shell.cover_placeholder = make_note_placeholder(ui);
}

std::string format_time(double ms)
{
	if (ms < 0.0 || !std::isfinite(ms))
		ms = 0.0;

	const long long total_seconds = static_cast<long long>(ms / 1000.0 + 0.5);
	const long long hours = total_seconds / 3600;
	const long long minutes = (total_seconds % 3600) / 60;
	const long long seconds = total_seconds % 60;

	char buffer[32];
	if (hours > 0)
		std::snprintf(buffer, sizeof(buffer), "%lld:%02lld:%02lld",
			hours, minutes, seconds);
	else
		std::snprintf(buffer, sizeof(buffer), "%lld:%02lld", minutes, seconds);
	return buffer;
}

void set_text(vgui_widget* widget, std::string& cache, const std::string& text)
{
	// 页面切换后部分标签控件为悬垂/空指针；缓存按「原文」比较，文本没变
	// 就不触碰 widget——这既避免悬垂访问，也保证语言切换（会整树 rebuild
	// 并清空 shown_* 缓存）后能用新语言重写。cache 存原文，译文只写入控件。
	if (!widget || cache == text)
		return;
	cache = text;
	const char* localized = music::i18n::tr(vgui_widget_get_context(widget),
		text.c_str());
	vgui_widget_set_text(widget, localized);
}

void show_notice(Shell& shell, std::string text, Uint64 duration_ms = 2500)
{
	// 纯静态提示在此直接译好；拼接提示的固定部分已在调用点用 tr() 翻译，
	// 这里再 tr 一次对译文是幂等的（译文不在 key 表里，原样返回）。
	shell.notice = music::i18n::tr(shell.ui, text.c_str());
	shell.notice_until = SDL_GetTicks() + duration_ms;
}

// 主窗口按需渲染：不经过 vgui setter 的视觉变化（波形后台完成、seek 落定）
// 需要显式叫醒一帧，否则暂停时界面可能停在旧画面。
void request_main_render(Shell& shell, int settle = 0)
{
	if (shell.main_window)
		shell.main_window->request_render(settle);
}

// ---- 睡眠定时（不持久化：每次启动都是关的）----
// 到点前 10 秒按剩余时间线性淡出引擎音量（不动 shell 的音量基准），
// 到点暂停并恢复音量——用户下次手动播放还是原来的响度。

// 剩余时间的展示文案；定时关闭时返回空串（设置页标签隐藏语义）。
std::string sleep_remaining_text(Shell& shell)
{
	if (!shell.sleep_timer_on)
		return {};
	const Uint64 now = SDL_GetTicks();
	if (now >= shell.sleep_deadline)
		return "即将暂停";
	const Uint64 remain_s = (shell.sleep_deadline - now) / 1000;
	char buf[32];
	if (remain_s >= 60)
		std::snprintf(buf, sizeof(buf), TZ("%u 分 %u 秒后暂停"),
			static_cast<unsigned>(remain_s / 60),
			static_cast<unsigned>(remain_s % 60));
	else
		std::snprintf(buf, sizeof(buf), TZ("%u 秒后暂停"),
			static_cast<unsigned>(remain_s));
	return buf;
}

void arm_sleep_timer(Shell& shell, int minutes)
{
	shell.sleep_minutes = minutes;
	shell.sleep_deadline = SDL_GetTicks() +
		static_cast<Uint64>(minutes) * 60'000;
	shell.sleep_timer_on = true;
	show_notice(shell, TZ("睡眠定时已开启：") + std::to_string(minutes) +
		TZ(" 分钟后暂停播放"), 3000);
}

void tick_sleep_timer(Shell& shell, const music::audio::Snapshot& snap)
{
	if (!shell.sleep_timer_on || !shell.audio)
		return;
	const Uint64 now = SDL_GetTicks();
	if (now >= shell.sleep_deadline)
	{
		shell.sleep_timer_on = false;
		// 恢复基础音量再暂停：淡出只动引擎瞬时音量，用户基准不变。
		shell.audio->set_volume(snap.volume);
		shell.audio->pause();
		show_notice(shell, "睡眠定时：已暂停播放", 3500);
		return;
	}
	const Uint64 remain = shell.sleep_deadline - now;
	if (remain < 10'000)
		shell.audio->set_volume(snap.volume *
			static_cast<float>(remain) / 10'000.0f);
}

void ab_clear(Shell& shell)
{
	shell.ab_a_ms = shell.ab_b_ms = -1.0;
	shell.ab_playback_id = 0;
}

void ab_set_point(Shell& shell, bool is_b)
{
	if (!shell.audio)
		return;
	const music::audio::Snapshot snap = shell.audio->snapshot();
	if (snap.duration_ms <= 0.0 || (snap.state != music::audio::PlayerState::Playing && snap.state != music::audio::PlayerState::Paused))
	{
		show_notice(shell, "没有可设置的曲目，请先播放", 2000);
		return;
	}
	if (!is_b)
	{
		shell.ab_a_ms = snap.position_ms;
		if (shell.ab_b_ms <= shell.ab_a_ms)
			shell.ab_b_ms = -1.0;
		shell.ab_playback_id = snap.playback_id;
		show_notice(shell, TZ("A 点已设置：") + format_time(shell.ab_a_ms), 2000);
		return;
	}
	if (snap.playback_id != shell.ab_playback_id || shell.ab_a_ms < 0.0)
	{
		show_notice(shell, "请先按 Alt+A 设置 A 点", 2000);
		return;
	}
	if (snap.position_ms <= shell.ab_a_ms)
	{
		show_notice(shell, "B 点必须晚于 A 点", 2000);
		return;
	}
	shell.ab_b_ms = snap.position_ms;
	show_notice(shell, TZ("B 点已设置：") + format_time(shell.ab_b_ms) + TZ("（Alt+X 清除）"), 2500);
}

// 全局快捷键动作（WM_HOTKEY 的 id 由帧循环转交）：1 播放/暂停 2 下一首 3 上一首 4 音量+ 5 音量-。
void toggle_playback(Shell& shell);
void on_prev_click(vgui_widget* widget, const vgui_event* event, void* user);
void on_next_click(vgui_widget* widget, const vgui_event* event, void* user);
void nudge_volume(Shell& shell, float step);
void apply_hotkey_action(Shell& shell, int action)
{
	vgui_event ev = {};
	ev.type = VGUI_EVENT_CLICK;
	switch (action)
	{
	case 1: toggle_playback(shell); break;
	case 2: on_next_click(nullptr, &ev, &shell); break;
	case 3: on_prev_click(nullptr, &ev, &shell); break;
	case 4: nudge_volume(shell, 0.05f); break;
	case 5: nudge_volume(shell, -0.05f); break;
	default: break;
	}
}

void tick_ab_loop(Shell& shell, const music::audio::Snapshot& snap)
{
	if (shell.ab_a_ms < 0.0 || shell.ab_b_ms <= shell.ab_a_ms || !shell.audio)
		return;
	if (snap.playback_id != shell.ab_playback_id)
	{
		ab_clear(shell);   // 已切歌/重播，旧 A-B 点作废
		return;
	}
	if (snap.state == music::audio::PlayerState::Playing && snap.position_ms >= shell.ab_b_ms)
		shell.audio->seek(shell.ab_a_ms, snap.playback_id);
}

// ---- 减少动画：把 vgui 的悬停/勾选过渡速率拉高到近似直通 ----
// vgui 默认 animation_speed=18（指数趋近），1000 时一帧内完成，视觉上
// 就是「无过渡」。主题切换会重设样式，apply_theme 之后要重新应用。
void apply_animation_speed(Shell& shell)
{
	if (!shell.ui)
		return;
	vgui_style style;
	vgui_context_get_style(shell.ui, &style);
	style.animation_speed = shell.reduce_animations ? 1000.0f : 18.0f;
	vgui_context_set_style(shell.ui, &style);
}

// 队列项只存路径；显示时优先用曲库里的真实标签（--open 的外部文件回退文件名）。
std::string display_title(Shell& shell, const std::string& path)
{
	if (const auto* t = shell.library.find_by_path(path))
		if (!t->title.empty() && t->title != t->path)
			return t->title;
	return music::playback::title_from_path(path);
}

std::string display_detail(Shell& shell, const std::string& path)
{
	if (const auto* t = shell.library.find_by_path(path))
	{
		std::string detail = t->artist + " · " + t->album + " · " +
			format_time(t->duration_ms);
		// 目录被移动/移动硬盘未连接时记录会保留并标 missing，这里直接写在
		// 行里，免得用户点了没反应还以为播放器坏了。
		return track_detail_suffix(*t, std::move(detail));
	}
	return path;
}

// 缺失曲目额外把行文字染色并挂 tooltip（完整路径太长，不便塞进 detail）。
void mark_missing_row(vgui_widget* list, vgui_item_id item,
	const music::library::Track* track)
{
	if (!list || !track || !track->missing)
		return;
	vgui_list_set_item_text_color(list, item, kMissing);
	const std::string tip = TZ("文件缺失：") +
		music::library::path_to_utf8(track->path);
	vgui_list_set_item_tooltip(list, item, tip.c_str());
}

// 有优先项时先显示队首和待播数；普通随机播放不预告具体曲目。
void update_next_up(Shell& shell)
{
	if (!shell.next_up)
		return;   // 不在队列页，没必要每帧拼字符串
	const std::size_t size = shell.queue.size();
	std::string next;
	if (const auto* pending = shell.queue.priority_next())
		next = TZ("下一首队列（") + std::to_string(shell.queue.priority_size()) +
			TZ(" 首）：") + display_title(shell, pending->path);
	else if (shell.repeat_mode == music::playback::RepeatMode::One && size > 0)
	{
		const std::size_t cur = shell.queue.current_index();
		next = cur == music::playback::PlayQueue::npos
			? TZ("下一首：单曲循环") : TZ("下一首：单曲循环 · ") +
				display_title(shell, shell.queue.at(cur).path);
	}
	else if (shell.shuffle_on && size > 0)
		next = TZ("下一首：随机播放");
	else
	{
		const std::size_t cur = shell.queue.current_index();
		const std::size_t at = cur == music::playback::PlayQueue::npos
			? 0 : cur + 1;
		if (at < size)
			next = TZ("下一首：") + display_title(shell, shell.queue.at(at).path);
		else if (shell.repeat_mode != music::playback::RepeatMode::Off && size > 0)
			next = TZ("下一首：") + display_title(shell, shell.queue.at(0).path);
		else
			next = TZ("下一首：队列已播完");
	}
	set_text(shell.next_up, shell.shown_next_up, next);
}

// 把「按当前循环/随机规则得出的下一首」推给引擎，供交叉淡化提前解码。
// 每帧调用：随机模式下 PlayQueue 会缓存一次抽选（重复询问不换目标），
// 这里只在结果变化时才真正通知引擎。
void push_next_to_engine(Shell& shell)
{
	if (!shell.audio)
		return;
	std::string next;
	std::uint64_t target_id = 0;
	// 真 gapless（M5）：无论交叉淡化开关，都把下一首路径告诉引擎——
	// 开淡化走淡入流；关淡化走无缝拼接（同采样率）或自然结束。
	const auto repeat = shell.repeat_mode;
	if (const auto* t = shell.queue.peek_next(shell.shuffle_on,
		repeat == music::playback::RepeatMode::All,
		repeat == music::playback::RepeatMode::One))
	{
		next = t->path;
		target_id = t->id;
	}
	if (next != shell.engine_next_path || target_id != shell.engine_next_target_id)
	{
		float next_gain = 0.0f;
		if (shell.rg_enabled)
		{
			if (const auto* t = shell.library.find_by_path(next))
				next_gain = t->rg_track_gain;
		}
		if (shell.audio->set_next_file(next, shell.last_advance_seq, next_gain, target_id))
		{
			shell.engine_next_path = std::move(next);
			shell.engine_next_target_id = target_id;
		}
	}
}

// 把当前播放现场写进 store（尚未落盘）；退出或定时刷新时由 save_session 落盘。
void capture_session(Shell& shell, const music::audio::Snapshot& snap)
{
	music::playback::SessionState s;
	s.queue.reserve(shell.queue.size());
	for (const auto& t : shell.queue.tracks())
		s.queue.push_back(t.path);
	const std::size_t cur = shell.queue.current_index();
	s.current_index = cur == music::playback::PlayQueue::npos
		? -1 : static_cast<std::int64_t>(cur);
	// 结束态保存的是「上一首的结尾」，留着它会导致下次「继续播放」直接
	// 跳到结尾再切歌，这里按 0 处理。
	const bool is_main_position = cur != music::playback::PlayQueue::npos &&
		!shell.queue.playing_priority() &&
		(snap.advance_seq == shell.last_advance_seq ||
			snap.advance_target_id == shell.queue.at(cur).id) &&
		snap.advance_path == shell.queue.at(cur).path &&
		snap.state != music::audio::PlayerState::Ended;
	s.position_ms = is_main_position ? snap.position_ms : 0.0;
	s.volume = snap.volume;
	s.shuffle = shell.shuffle_on;
	s.repeat = shell.repeat_mode;
	s.muted = shell.muted;
	// 桌面歌词：开关/锁定态/窗口位置随播放现场一起保存。位置读取的是
	// 浮层实际窗口（隐藏时也能读），下次启动原样恢复。
	s.desktop_lyrics = shell.desktop_lyrics_on;
	s.desktop_lyrics_locked = shell.desktop_lyrics
		? shell.desktop_lyrics->locked() : shell.desktop_lyrics_locked;
	if (shell.desktop_lyrics)
		shell.desktop_lyrics->position(&s.desktop_lyrics_x,
			&s.desktop_lyrics_y);
	if (shell.mini_window && shell.mini_window->window)
		SDL_GetWindowPosition(shell.mini_window->window, &s.mini_x, &s.mini_y);
	s.desktop_lyrics_follow_theme = shell.desktop_lyrics_follow_theme;
	s.desktop_lyrics_color = shell.desktop_lyrics_color;
	s.desktop_lyrics_stroke_color = shell.desktop_lyrics_stroke_color;
	s.desktop_lyrics_stroke_width = shell.desktop_lyrics_stroke_width;
	s.desktop_lyrics_shadow_color = shell.desktop_lyrics_shadow_color;
	s.desktop_lyrics_shadow_x = shell.desktop_lyrics_shadow_x;
	s.desktop_lyrics_shadow_y = shell.desktop_lyrics_shadow_y;
	s.desktop_lyrics_base_color = shell.desktop_lyrics_base_color;
	s.lyrics_offset_ms = shell.lyrics_offset_ms;
	// 当前页随会话保存：歌词页是整树骨架、启动恢复没有返回上下文，存它的返回页。
	{
		Page saved_page = shell.current_page == Page::Lyrics &&
			shell.lyrics_return_page != Page::Lyrics
			? shell.lyrics_return_page : shell.current_page;
		s.page = static_cast<int>(saved_page == Page::Lyrics ? Page::Home : saved_page);
	}
	shell.store.set_session(std::move(s));
}

void save_session(Shell& shell, const music::audio::Snapshot& snap, bool force)
{
	if (!shell.persist_enabled)
		return;
	const Uint64 now = SDL_GetTicks();
	if (!force && now - shell.last_session_save_at < 5000)
		return;
	shell.last_session_save_at = now;
	capture_session(shell, snap);
	shell.store.save();
}

// 结构变化（歌单增删、收藏、切歌）后立即落盘，避免退出前丢失用户操作。
bool persist_now(Shell& shell)
{
	if (!shell.persist_enabled)
		return false;
	shell.last_session_save_at = SDL_GetTicks();
	if (shell.audio)
		capture_session(shell, shell.audio->snapshot());
	return shell.store.save();
}

// 引擎已通过交叉淡化无缝切到下一首（advance_seq 变化）：把播放队列、
// 历史记录对齐过去。不调用 play_queue_index——那会让引擎重新打开文件、
// 打断正在进行的播放。
void adopt_engine_advance(Shell& shell, const music::audio::Snapshot& snap)
{
	shell.last_advance_seq = snap.advance_seq;
	// 引擎已经消费这条指令；新队首即使是同一路径也要重新提交。
	shell.engine_next_path.clear();
	shell.engine_next_target_id = 0;
	const auto& promoted = snap.advance_path;
	if (promoted.empty())
		return;
	const auto* previous = shell.queue.current();
	const auto previous_id = previous ? previous->id : 0;
	if (!shell.queue.adopt_next(snap.advance_target_id, shell.shuffle_on,
		shell.repeat_mode == music::playback::RepeatMode::One))
		return;
	// 单曲循环的原地重播不重复记历史（与自然结束时的语义一致）。
	if (snap.advance_target_id != previous_id)
		shell.store.record_play(promoted, display_title(shell, promoted));
	persist_now(shell);
}

bool can_play_path(Shell& shell, const std::string& path)
{
	// 已知缺失的文件不进入解码器。
	if (const auto* t = shell.library.find_by_path(path); t && t->missing)
	{
		show_notice(shell, TZ("文件缺失，无法播放：") + t->title, 2600);
		return false;
	}
	return true;
}

void accept_track_start(Shell& shell, const std::string& path,
	music::audio::AudioEngine::PlayRequest request, bool record, bool priority)
{
	// 只有「按播放键继续上次聆听」才继承恢复位置；手动切歌一律从头播放。
	if (!shell.resume_seek_armed)
		shell.resume_seek_ms = -1.0;
	shell.resume_seek_armed = false;

	shell.last_advance_seq = request.advance_seq;
	shell.last_play_request_id = request.playback_id;
	shell.engine_next_path.clear();
	shell.engine_next_target_id = 0;
	push_next_to_engine(shell);
	shell.pending_priority_start = priority ? request.playback_id : 0;
	shell.pending_priority_path = priority ? path : std::string{};
	if (record && !priority)
	{
		shell.store.record_play(path, display_title(shell, path));
		persist_now(shell);
	}
}

void play_queue_index(Shell& shell, std::size_t index)
{
	if (!shell.audio || index >= shell.queue.size())
		return;
	const auto& path = shell.queue.at(index).path;
	if (!can_play_path(shell, path))
		return;
	shell.queue.set_current(index);
	accept_track_start(shell, path, shell.audio->play_file(path), true, false);
}

void play_next(Shell& shell, bool manual)
{
	using music::playback::RepeatMode;
	const bool repeat_one = !manual && shell.repeat_mode == RepeatMode::One;
	const bool repeat_all = shell.repeat_mode == RepeatMode::All ||
		(manual && shell.repeat_mode == RepeatMode::One);
	std::size_t attempts = shell.queue.size() + shell.queue.priority_size();
	while (attempts > 0)
	{
		const auto* candidate = shell.queue.peek_next(shell.shuffle_on, repeat_all, repeat_one);
		if (!candidate)
			return;
		const auto id = candidate->id;
		const bool priority = candidate == shell.queue.priority_next();
		const std::string path = candidate->path;
		if (!can_play_path(shell, path))
		{
			--attempts;
			if (priority)
				shell.queue.discard_priority_next();
			else if (repeat_one)
				return;
			else
				shell.queue.adopt_next(id, shell.shuffle_on);
			continue;
		}
		const auto request = shell.audio->play_file(path, shell.last_advance_seq);
		if (!request.playback_id)
		{
			const auto snap = shell.audio->snapshot();
			adopt_engine_advance(shell, snap);
			if (snap.advance_target_id == id)
				return; // 目标刚好已由引擎转正，不重播它。
			continue;
		}
		const bool record = !repeat_one || shell.queue.playing_priority();
		shell.queue.adopt_next(id, shell.shuffle_on, repeat_one);
		accept_track_start(shell, path, request, record, priority);
		return;
	}
}

void enqueue_paths(Shell& shell, std::vector<std::string> paths)
{
	if (paths.empty())
		return;

	const std::size_t first = shell.queue.size();
	bool added = false;
	for (std::string& path : paths)
	{
		if (path.empty())
			continue;
		shell.queue.add(std::move(path));
		added = true;
	}
	if (added)
		play_queue_index(shell, first);
}

void update_queue_view(Shell& shell)
{
	if (!shell.song_list)
		return;

	const std::uint64_t revision = shell.queue.revision();
	if (revision != shell.shown_queue_revision)
	{
		shell.shown_queue_revision = revision;
		vgui_list_clear(shell.song_list);

		const auto& tracks = shell.queue.tracks();
		for (std::size_t i = 0; i < tracks.size(); ++i)
		{
			// 队列里只有路径；显示真实标题与「艺术家 · 专辑 · 时长」。
			const std::string title = display_title(shell, tracks[i].path);
			const std::string detail = display_detail(shell, tracks[i].path);
			vgui_item_id item = vgui_list_add_item(shell.song_list,
				title.c_str(),
				reinterpret_cast<void*>(static_cast<std::uintptr_t>(i + 1)));
			vgui_list_set_item_detail(shell.song_list, item, detail.c_str());
			mark_missing_row(shell.song_list, item,
				shell.library.find_by_path(tracks[i].path));
		}

		set_text(shell.queue_count, shell.shown_queue_count,
			std::to_string(tracks.size()) + TZ(" 首"));
		shell.shown_current = music::playback::PlayQueue::npos;
	}

	const bool has_tracks = !shell.queue.empty() || shell.queue.priority_next() ||
		shell.queue.playing_priority();
	vgui_widget_set_visible(shell.empty_card, !has_tracks);
	vgui_widget_set_visible(shell.queue_panel, has_tracks);
	const std::size_t current = shell.queue.playing_priority()
		? music::playback::PlayQueue::npos : shell.queue.current_index();

	// 历史区重填：只在队列结构或当前曲目变化时（本函数每帧都可能被调）。
	if (shell.queue_history_list && shell.queue_history_panel)
	{
		const std::pair<std::uint64_t, std::size_t> key = { revision, current };
		if (!shell.shown_history_valid || key != shell.shown_history_key)
		{
			shell.shown_history_valid = true;
			shell.shown_history_key = key;
			vgui_list_clear(shell.queue_history_list);
			const std::size_t count = current == music::playback::PlayQueue::npos
				? 0 : current;
			const std::size_t begin = count > 10 ? count - 10 : 0;
			const auto& tracks = shell.queue.tracks();
			for (std::size_t i = begin; i < count && i < tracks.size(); ++i)
			{
				const std::string title = display_title(shell, tracks[i].path);
				const std::string detail = display_detail(shell, tracks[i].path);
				const vgui_item_id item = vgui_list_add_item(
					shell.queue_history_list, title.c_str(),
					reinterpret_cast<void*>(static_cast<std::uintptr_t>(i + 1)));
				vgui_list_set_item_detail(shell.queue_history_list, item, detail.c_str());
				mark_missing_row(shell.queue_history_list, item,
					shell.library.find_by_path(tracks[i].path));
			}
			vgui_widget_set_size(shell.queue_history_list, 0.0f,
				detail_list_row_height(shell.queue_history_list) *
					static_cast<float>(count - begin));
			vgui_widget_set_visible(shell.queue_history_list,
				shell.queue_history_expanded);
			if (shell.queue_history_label)
			{
				const std::string text = std::string(
						shell.queue_history_expanded ? "▾ " : "▸ ") +
					TZ("历史") + " · " + std::to_string(count) + TZ(" 首");
				vgui_widget_set_text(shell.queue_history_label, text.c_str());
			}
			vgui_widget_set_visible(shell.queue_history_panel, count > 0);
		}
	}
	if (current != shell.shown_current)
	{
		shell.shown_current = current;
		if (current != music::playback::PlayQueue::npos)
		{
			vgui_item_id item = vgui_list_get_item_at(shell.song_list,
				static_cast<int>(current));
			if (item)
			{
				vgui_list_select(shell.song_list, item, 1);
				vgui_list_scroll_to_item(shell.song_list, item,
					VGUI_SCROLL_ALIGN_NEAREST);
			}
		}
		else
		{
			vgui_list_clear_selection(shell.song_list);
		}
	}
}

// ---- 拖拽排序（队列页 / 歌单详情共用）----
// vgui 的列表没有公开「行矩形」，这里用命中测试二分出行带的上下边界：
// 既可画插入线，也能判断松手时落在行的上半还是下半。
struct RowBand
{
	int index = -1;
	float top = 0.0f;
	float bottom = 0.0f;
};

bool list_item_index(vgui_widget* list, vgui_item_id item, int& out)
{
	const int count = vgui_list_get_count(list);
	for (int i = 0; i < count; ++i)
		if (vgui_list_get_item_at(list, i) == item)
		{
			out = i;
			return true;
		}
	return false;
}

bool probe_row_band(vgui_widget* list, float local_x, float local_y, RowBand& out)
{
	if (!list)
		return false;
	const vgui_item_id item = vgui_list_item_at_point(list, local_x, local_y);
	if (!item)
		return false;
	float rx = 0.0f, ry = 0.0f, rw = 0.0f, rh = 0.0f;
	vgui_widget_get_rect(list, &rx, &ry, &rw, &rh);
	if (rh <= 1.0f)
		return false;

	auto same = [&](float y)
	{
		return vgui_list_item_at_point(list, local_x, y) == item;
	};
	float a = local_y, b = rh;
	for (int i = 0; i < 12 && b - a > 0.25f; ++i)   // 下边界
	{
		const float mid = (a + b) * 0.5f;
		if (same(mid))
			a = mid;
		else
			b = mid;
	}
	out.bottom = a;
	a = 0.0f;
	b = local_y;
	for (int i = 0; i < 12 && b - a > 0.25f; ++i)   // 上边界
	{
		const float mid = (a + b) * 0.5f;
		if (same(mid))
			b = mid;
		else
			a = mid;
	}
	out.top = b;

	int index = -1;
	if (!list_item_index(list, item, index))
		return false;
	out.index = index;
	return true;
}

// 松手点 → 插入位置（0..count，表示插到第 N 行之前）；list_y 回填插入线。
int drop_insert_index(vgui_widget* list, float x, float y, float* line_y)
{
	float rx = 0.0f, ry = 0.0f, rw = 0.0f, rh = 0.0f;
	vgui_widget_get_rect(list, &rx, &ry, &rw, &rh);
	const int count = vgui_list_get_count(list);

	RowBand band;
	if (!probe_row_band(list, x - rx, y - ry, band))
	{
		if (line_y)
			*line_y = ry + rh - 2.0f;
		return count;   // 空白处 → 追加到末尾
	}
	const float mid = (band.top + band.bottom) * 0.5f;
	const bool lower = (y - ry) > mid;
	if (line_y)
		*line_y = ry + (lower ? band.bottom : band.top);
	return band.index + (lower ? 1 : 0);
}

// 拖拽来源：0 无、1 队列、2 歌单详情。
int queue_row_drag(void* user, vgui_item_id item, int index, vgui_drag_payload* out)
{
	auto* shell = static_cast<Shell*>(user);
	if (!shell || index < 0 ||
		static_cast<std::size_t>(index) >= shell->queue.size())
		return 0;
	shell->drag_kind = 1;
	shell->drag_index = static_cast<std::size_t>(index);
	if (out)
	{
		out->kind = VGUI_DRAG_CUSTOM;
		out->text = "调整队列顺序";
		out->id = item;
	}
	return 1;
}

int playlist_row_drag(void* user, vgui_item_id item, int index,
	vgui_drag_payload* out)
{
	auto* shell = static_cast<Shell*>(user);
	if (!shell || index < 0 ||
		static_cast<std::size_t>(index) >= shell->playlist_track_view.size())
		return 0;
	shell->drag_kind = 2;
	shell->drag_index = static_cast<std::size_t>(index);
	if (out)
	{
		out->kind = VGUI_DRAG_CUSTOM;
		out->text = "调整歌单顺序";
		out->id = item;
	}
	return 1;
}

void drag_hover_impl(Shell& shell, int kind, vgui_widget* list, float x, float y,
	vgui_drop_hint* hint)
{
	if (!hint || !list || shell.drag_kind != kind)
		return;
	float line = 0.0f;
	drop_insert_index(list, x, y, &line);
	float rx = 0.0f, ry = 0.0f, rw = 0.0f, rh = 0.0f;
	vgui_widget_get_rect(list, &rx, &ry, &rw, &rh);
	hint->kind = VGUI_DROP_HINT_LINE;
	hint->x = rx + 4.0f;
	hint->y = line - 1.0f;
	hint->w = rw - 8.0f;
	hint->h = 2.0f;
}

int drag_drop_impl(Shell& shell, int kind, vgui_widget* list, float x, float y)
{
	if (!list || shell.drag_kind != kind ||
		shell.drag_index == music::playback::PlayQueue::npos)
		return 0;
	const std::size_t from = shell.drag_index;
	shell.drag_index = music::playback::PlayQueue::npos;

	const int insert_at = drop_insert_index(list, x, y, nullptr);
	std::size_t to = static_cast<std::size_t>(insert_at);
	if (to > from)
		--to;                    // 先删后插，目标位置要左移一位
	if (to == from)
		return 0;

	if (kind == 1)
	{
		if (!shell.queue.move(from, to))
			return 0;
		persist_now(shell);
		show_notice(shell, "已调整队列顺序", 1500);
		return 1;
	}

	const auto* pl = shell.store.find_playlist(shell.selected_playlist_id);
	if (!pl || to >= pl->paths.size())
		return 0;
	if (!shell.store.move_track(shell.selected_playlist_id, from, to))
		return 0;
	persist_now(shell);
	fill_playlist_tracks(shell);
	return 1;
}

// ---- 资源管理器拖入（M6）：音频文件加入队列并从第一个开始播放，
// 文件夹加入扫描目录并立即补扫。整窗生效——根控件挂同一个 drop target，
// 队列/歌单列表的行拖拽目标是更深的控件，只拦截内部 CUSTOM 拖拽；
// 文件拖到列表上方时也转发到这里（否则会被列表目标拒绝且不上溯）。
void handle_os_file_drop(Shell& shell, const vgui_drag_payload* payload)
{
	if (!payload || payload->kind != VGUI_DRAG_FILES ||
		payload->file_count <= 0)
		return;
	const auto extensions = music::library::supported_extensions();
	int added = 0, folders = 0, skipped = 0;
	std::size_t first_index = music::playback::PlayQueue::npos;
	for (int i = 0; i < payload->file_count; ++i)
	{
		const char* raw = payload->files[i];
		if (!raw || !*raw)
			continue;
		// SDL 交付的路径是 UTF-8；fs::path 窄字符构造走 ACP，中文路径必须
		// 走 path_from_utf8（与曲库统一）。
		const std::filesystem::path p = music::library::path_from_utf8(raw);
		std::error_code ec;
		if (std::filesystem::is_directory(p, ec))
		{
			shell.library.add_folder(raw);
			++folders;
			continue;
		}
		std::string ext = music::library::path_to_utf8(p.extension());
		for (char& c : ext)
			c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
		if (std::find(extensions.begin(), extensions.end(), ext) ==
			extensions.end())
		{
			++skipped;
			continue;
		}
		shell.queue.add(raw);
		if (first_index == music::playback::PlayQueue::npos)
			first_index = shell.queue.size() - 1;
		++added;
	}
	if (folders > 0)
	{
		shell.library.scan_async();
		show_notice(shell, TZ("已加入 ") + std::to_string(folders) +
			TZ(" 个扫描目录，正在扫描…"), 2500);
	}
	if (added > 0)
	{
		play_queue_index(shell, first_index);
		std::string msg = TZ("已加入 ") + std::to_string(added) + TZ(" 首并开始播放");
		if (folders > 0)
			msg += TZ("（另有 ") + std::to_string(folders) + TZ(" 个目录正在扫描）");
		if (skipped > 0)
			msg += TZ(" · 跳过 ") + std::to_string(skipped) + TZ(" 个不支持的文件");
		show_notice(shell, msg, 3000);
	}
	else if (folders == 0 && skipped > 0)
	{
		show_notice(shell, "拖入的文件都不是受支持的音频格式", 2500);
	}
}

int osfile_can_accept(void* user, const vgui_drag_payload* payload)
{
	(void)user;
	return payload && payload->kind == VGUI_DRAG_FILES;
}

void osfile_hover(void* user, const vgui_drag_payload* payload, float x, float y,
	vgui_drop_hint* hint)
{
	// 整窗接收不需要插入指示；把 hint 置空即可。
	(void)user;
	(void)payload;
	(void)x;
	(void)y;
	if (hint)
		*hint = {};
}

int osfile_drop(void* user, const vgui_drag_payload* payload, float x, float y)
{
	(void)x;
	(void)y;
	auto* shell = static_cast<Shell*>(user);
	if (!shell)
		return 0;
	handle_os_file_drop(*shell, payload);
	return 1;
}

// 窗口状态恢复用：点是否落在某个显示器的范围内（SDL3 DisplayID 接口）。
bool window_point_on_display(int x, int y)
{
	int count = 0;
	SDL_DisplayID* displays = SDL_GetDisplays(&count);
	if (!displays)
		return false;
	bool on_screen = false;
	for (int i = 0; i < count; ++i)
	{
		SDL_Rect bounds{};
		if (SDL_GetDisplayBounds(displays[i], &bounds) &&
			x >= bounds.x && x < bounds.x + bounds.w &&
			y >= bounds.y && y < bounds.y + bounds.h)
		{
			on_screen = true;
			break;
		}
	}
	SDL_free(displays);
	return on_screen;
}

int queue_can_accept(void* user, const vgui_drag_payload* payload)
{
	auto* shell = static_cast<Shell*>(user);
	return shell && payload && (payload->kind == VGUI_DRAG_FILES ||
		(payload->kind == VGUI_DRAG_CUSTOM && shell->drag_kind == 1));
}

void queue_hover(void* user, const vgui_drag_payload* payload, float x, float y,
	vgui_drop_hint* hint)
{
	// 系统文件拖入不在列表里画插入线（落点交给 osfile 逻辑）。
	if (payload && payload->kind == VGUI_DRAG_FILES)
	{
		if (hint)
			*hint = {};
		return;
	}
	auto* shell = static_cast<Shell*>(user);
	if (shell)
		drag_hover_impl(*shell, 1, shell->song_list, x, y, hint);
}

int queue_drop(void* user, const vgui_drag_payload* payload, float x, float y)
{
	auto* shell = static_cast<Shell*>(user);
	if (!shell)
		return 0;
	if (payload && payload->kind == VGUI_DRAG_FILES)
	{
		handle_os_file_drop(*shell, payload);
		return 1;
	}
	return drag_drop_impl(*shell, 1, shell->song_list, x, y);
}

int playlist_can_accept(void* user, const vgui_drag_payload* payload)
{
	auto* shell = static_cast<Shell*>(user);
	return shell && payload && (payload->kind == VGUI_DRAG_FILES ||
		(payload->kind == VGUI_DRAG_CUSTOM && shell->drag_kind == 2));
}

void playlist_hover(void* user, const vgui_drag_payload* payload, float x, float y,
	vgui_drop_hint* hint)
{
	if (payload && payload->kind == VGUI_DRAG_FILES)
	{
		if (hint)
			*hint = {};
		return;
	}
	auto* shell = static_cast<Shell*>(user);
	if (shell)
		drag_hover_impl(*shell, 2, shell->playlist_tracks, x, y, hint);
}

int playlist_drop(void* user, const vgui_drag_payload* payload, float x, float y)
{
	auto* shell = static_cast<Shell*>(user);
	if (!shell)
		return 0;
	if (payload && payload->kind == VGUI_DRAG_FILES)
	{
		handle_os_file_drop(*shell, payload);
		return 1;
	}
	return drag_drop_impl(*shell, 2, shell->playlist_tracks, x, y);
}

void refresh_player(Shell& shell)
{
	if (!shell.audio)
		return;

	if (!shell.pending_paths.empty())
	{
		std::vector<std::string> pending = std::move(shell.pending_paths);
		shell.pending_paths.clear();
		enqueue_paths(shell, std::move(pending));
	}
	update_queue_view(shell);
	update_next_up(shell);

	if (shell.pending_seek_ms >= 0.0 && SDL_GetTicks() >= shell.pending_seek_at)
	{
		const double target = shell.pending_seek_ms;
		shell.pending_seek_ms = -1.0;
		if (shell.audio->seek(target, shell.pending_seek_playback_id))
		{
			shell.seek_hold_until = SDL_GetTicks() + 250;
			shell.seek_hold_playback_id = shell.pending_seek_playback_id;
			// 暂停时拖动进度条：位置落定不经过 vgui setter，补一帧刷新滑块。
			request_main_render(shell);
		}
	}

	const music::audio::Snapshot snap = shell.audio->snapshot();

	bool priority_failed = false;
	if (shell.pending_priority_start && snap.playback_id >= shell.pending_priority_start &&
		snap.state != music::audio::PlayerState::Loading)
	{
		const bool exact = snap.playback_id == shell.pending_priority_start;
		priority_failed = exact && snap.state == music::audio::PlayerState::Error;
		if ((exact && (snap.state == music::audio::PlayerState::Playing ||
			snap.state == music::audio::PlayerState::Paused ||
			snap.state == music::audio::PlayerState::Ended)) ||
			(!exact && snap.advance_seq != shell.last_advance_seq))
		{
			const auto& path = shell.pending_priority_path;
			shell.store.record_play(path, display_title(shell, path));
			persist_now(shell);
		}
		if (priority_failed)
			show_notice(shell, TZ("已跳过无法播放的下一首：") +
				display_title(shell, shell.pending_priority_path), 2600);
		shell.pending_priority_start = 0;
		shell.pending_priority_path.clear();
	}

	// 无缝转正不经过 Ended，先对齐实际曲目，再刷新标题和处理自然结束。
	if (snap.advance_seq != shell.last_advance_seq)
		adopt_engine_advance(shell, snap);

	// 恢复上次播放位置：等解码器真正进入 Playing、拿到时长后再 seek，
	// 否则 Loading 阶段发出的 seek 会被解码器打开流程冲掉。
	if (shell.resume_seek_ms > 0.0 &&
		snap.state == music::audio::PlayerState::Playing &&
		snap.duration_ms > 0.0)
	{
		const double target = std::min(shell.resume_seek_ms, snap.duration_ms);
		shell.resume_seek_ms = -1.0;
		shell.seek_hold_until = SDL_GetTicks() + 300;
		shell.seek_hold_playback_id = snap.playback_id;
		if (shell.audio->seek(target, snap.playback_id))
			show_notice(shell, "已从上次位置继续", 2200);
	}

	// 播放栏标题与封面都按当前队列项的真实路径回曲库取：解码器的标签
	// 有时读不到（退化成文件名），曲库里的 title 才是用户看到的那一个。
	const music::library::Track* current_track = nullptr;
	if (const auto* cur = shell.queue.current())
		current_track = shell.library.find_by_path(cur->path);

	std::string now_title = snap.title;
	if (current_track && !current_track->title.empty())
		now_title = current_track->title;
	set_text(shell.now_playing, shell.shown_title,
		now_title.empty() ? "未在播放" : now_title);

	// 播放栏封面：按当前队列项的真实路径查曲库，仅在 key 变化时换纹理。
	std::string cover_key;
	if (current_track)
		cover_key = current_track->cover;
	// 播放栏封面不随内容区重建，纹理回收时必须把它钉住。
	shell.pinned_cover = cover_key;
	if (cover_key != shell.shown_cover)
	{
		shell.shown_cover = cover_key;
		vgui_texture* tex = cover_texture(shell, cover_key);
		// 无封面时显示文本 ♪（字体渲染），有封面时显示图片、隐藏文本。
		if (shell.player_note)
			vgui_widget_set_visible(shell.player_note, tex ? 0 : 1);
		if (shell.player_cover)
		{
			vgui_widget_set_visible(shell.player_cover, tex ? 1 : 0);
			vgui_image_set_texture(shell.player_cover, tex);
			vgui_image_set_tint(shell.player_cover,
				tex ? static_cast<vgui_color>(0xFFFFFFFFu) : kAccent);
		}
	}

	std::string status;
	const bool notice_active =
		!shell.notice.empty() && SDL_GetTicks() < shell.notice_until;
	if (snap.state == music::audio::PlayerState::Error)
		status = snap.error.empty() ? TZ("播放出错") : TZ("错误：") + snap.error;
	else if (notice_active)
		status = shell.notice;
	else
	{
		switch (snap.state)
		{
		case music::audio::PlayerState::Stopped: status = "选择一首歌曲开始"; break;
		case music::audio::PlayerState::Loading: status = "正在加载…"; break;
		case music::audio::PlayerState::Playing: status = "播放中"; break;
		case music::audio::PlayerState::Paused:  status = "已暂停"; break;
		case music::audio::PlayerState::Ended:   status = "播放结束"; break;
		case music::audio::PlayerState::Error:   break;
		}
	}
	set_text(shell.status, shell.shown_status, status);

	const bool active = snap.state == music::audio::PlayerState::Playing ||
		snap.state == music::audio::PlayerState::Loading;
	// 中央按钮是纯图标：播放中/加载中显示暂停双竖条，其余状态显示播放三角
	// （Ended 也用三角表示「重播」）。只在状态变化时换纹理，避免逐帧重设。
	const int wanted_play_icon = active ? 1 : 0;
	if (shell.play_icon && shell.shown_play_icon != wanted_play_icon)
	{
		shell.shown_play_icon = wanted_play_icon;
		vgui_image_set_texture(shell.play_icon,
			active ? shell.icon_pause : shell.icon_play);
	}

	if (shell.decode_ranges != snap.decoded_ranges)
	{
		shell.decode_ranges = snap.decoded_ranges;
		request_main_render(shell);   // 后台解码推进，补一帧刷新矩形
	}
	shell.waveform.update(snap.playback_id, snap.advance_path, snap.duration_ms);
	if (shell.waveform.revision() != shell.waveform_revision)
	{
		shell.waveform_revision = shell.waveform.revision();
		// 后台波形完成/换曲清空不经过 vgui setter，暂停时也要补一帧。
		request_main_render(shell);
	}
	if (shell.seek_button && !vgui_context_has_pointer_capture(shell.ui))
		shell.seek_button = 0;
	shell.slider_playback_id = snap.duration_ms > 0.0 ? snap.playback_id : 0;
	const bool slider_active = (shell.seek_button == 1 && shell.seek_playback_id == snap.playback_id) ||
		(shell.pending_seek_ms >= 0.0 && shell.pending_seek_playback_id == snap.playback_id) ||
		(shell.seek_hold_playback_id == snap.playback_id && SDL_GetTicks() < shell.seek_hold_until);
	if (snap.duration_ms > 0.0)
	{
		if (shell.slider_duration_ms != snap.duration_ms)
		{
			shell.slider_duration_ms = snap.duration_ms;
			vgui_widget_set_range(shell.seek, 0.0f,
				static_cast<float>(snap.duration_ms));
		}
		if (!slider_active)
			vgui_widget_set_value(shell.seek,
				static_cast<float>(std::clamp(snap.position_ms, 0.0, snap.duration_ms)));
	}
	else if (shell.slider_duration_ms != 0.0)
	{
		shell.slider_duration_ms = 0.0;
		vgui_widget_set_range(shell.seek, 0.0f, 1.0f);
		vgui_widget_set_value(shell.seek, 0.0f);
	}

	double shown_position = snap.position_ms;
	if (slider_active && snap.duration_ms > 0.0)
		shown_position = vgui_widget_get_value(shell.seek);
	set_text(shell.time_cur, shell.shown_time_cur, format_time(shown_position));
	set_text(shell.time_total, shell.shown_time_total, format_time(snap.duration_ms));

	if (priority_failed)
		play_next(shell, false);
	else if (snap.state == music::audio::PlayerState::Ended &&
		snap.playback_id >= shell.last_play_request_id &&
		snap.playback_id != shell.last_ended_playback_id)
	{
		shell.last_ended_playback_id = snap.playback_id;
		play_next(shell, false);
	}
	// 交叉淡化：放在最后——前面的 Ended 处理与引擎转正对齐都可能刚改过
	// 队列/当前曲目，这里推给引擎的必须是最终状态（无变化时零开销）。
	push_next_to_engine(shell);
	// 防休眠（M6）：播放期间阻止系统进入睡眠；暂停/停止立即释放。
	// 只在状态翻转时调 API（SetThreadExecutionState 是进程级开关）。
	{
		const bool playing =
			snap.state == music::audio::PlayerState::Playing;
		if (playing != shell.sleep_guard_active)
		{
			shell.sleep_guard_active = playing;
#ifdef _WIN32
			SetThreadExecutionState(playing
				? ES_CONTINUOUS | ES_SYSTEM_REQUIRED
				: ES_CONTINUOUS);
#endif
		}
	}

	// 播放现场每 5 秒节流写盘；结构性变更由 persist_now() 立即落盘。
	save_session(shell, snap, false);
	// 歌词页：按引擎实际在播的文件刷新歌词、高亮与滚动（交叉淡化转正后同步）。
	update_lyrics(shell, snap);

	// ---- SMTC 系统媒体面板（M6）----
	if (shell.smtc_ready)
	{
		const bool playing = snap.state == music::audio::PlayerState::Playing;
		// 面板展示「引擎实际在播」的曲目：自然播放 = UI 当前项；交叉淡化
		// 转正后 advance_path 是淡入的那首。
		const std::string& smtc_path = !snap.advance_path.empty()
			? snap.advance_path
			: (shell.queue.current_index() < shell.queue.tracks().size()
				? shell.queue.tracks()[shell.queue.current_index()].path
				: std::string{});
		const music::library::Track* t =
			smtc_path.empty() ? nullptr : shell.library.find_by_path(smtc_path);
		const std::string track_sig = smtc_path + "|" + snap.title + "|" +
			std::to_string(playing);
		if (track_sig != shell.smtc_track_sig)
		{
			shell.smtc_track_sig = track_sig;
			std::string cover_path;
			if (t && !t->cover.empty())
				cover_path = music::library::path_to_utf8(
					shell.library.covers().path_of(t->cover));
			shell.smtc.set_track(
				t && !t->title.empty() ? t->title : snap.title,
				t ? t->artist : std::string{},
				t ? t->album : std::string{}, cover_path);
			shell.smtc.set_status(playing);
			shell.smtc_playing = playing;
			shell.smtc_pos_at = 0;   // 换曲立即推一次进度
			// ReplayGain：换曲（含交叉淡化转正）应用新曲目的增益。
			shell.audio->set_track_gain(
				shell.rg_enabled && t ? t->rg_track_gain : 0.0f);
		}
		else if (playing != shell.smtc_playing)
		{
			shell.smtc.set_status(playing);
			shell.smtc_playing = playing;
		}
		// 进度每秒推一次（SMTC 面板不会自己走秒）。
		const Uint64 now = SDL_GetTicks();
		if (playing && now - shell.smtc_pos_at >= 1000)
		{
			shell.smtc_pos_at = now;
			shell.smtc.set_timeline(snap.position_ms / 1000.0,
				snap.duration_ms / 1000.0);
		}
	}
}

void pick_audio_file(Shell& shell)
{
	vgui::file_dialog_options options;
	options.title = "打开音频文件";
	options.accept_label = "打开";
	options.cancel_label = "取消";
	options.allow_many = true;
	options.filters = {
		{ "音频文件", "*.wav;*.mp3;*.flac;*.ogg;*.oga;*.opus;*.mid;*.midi" },
		{ "所有文件", "*" },
	};

	Shell* target = &shell;
	const bool shown = vgui::open_file(options,
		[target](const vgui::file_dialog_result& result)
		{
			if (result.failed())
			{
				show_notice(*target, TZ("打开文件失败：") + result.error, 4000);
				return;
			}
			if (!result.ok())
				return;
			target->pending_paths.insert(target->pending_paths.end(),
				result.paths.begin(), result.paths.end());
		});
	if (!shown)
		show_notice(shell, "系统文件对话框不可用", 4000);
}

void on_open_click(vgui_widget* widget, const vgui_event* event, void* user)
{
	(void)widget;
	if (event->type != VGUI_EVENT_CLICK)
		return;
	pick_audio_file(*static_cast<Shell*>(user));
}

void on_clear_search_click(vgui_widget* widget, const vgui_event* event,
	void* user)
{
	(void)widget;
	if (event->type != VGUI_EVENT_CLICK)
		return;
	clear_search_or_selection(*static_cast<Shell*>(user));
}

// 歌曲页排序模式（与 PlaybackStore 的 song_sort_mode 对应）：
// 0 专辑（库默认序：专辑→碟号→音轨号）/1 标题/2 艺术家/3 时长/4 年份/5 播放次数/6 最近添加。
std::string song_sort_button_text(int mode)
{
	switch (mode)
	{
	case 1: return TZ("排序：标题");
	case 2: return TZ("排序：艺术家");
	case 3: return TZ("排序：时长");
	case 4: return TZ("排序：年份");
	case 5: return TZ("排序：播放次数");
	case 6: return TZ("排序：最近添加");
	default: return TZ("排序：专辑");
	}
}

void sort_song_hits(std::vector<const music::library::Track*>& hits, int mode)
{
	using Track = music::library::Track;
	auto artist_key = [](const Track* t) {
		return to_lower(t->artist.empty() ? t->album_artist : t->artist);
	};
	std::stable_sort(hits.begin(), hits.end(), [&](const Track* a, const Track* b) {
		switch (mode)
		{
		case 1: {
			const std::string x = to_lower(a->title), y = to_lower(b->title);
			return x != y ? x < y : to_lower(a->album) < to_lower(b->album);
		}
		case 2: {
			const std::string x = artist_key(a), y = artist_key(b);
			if (x != y) return x < y;
			const std::string xa = to_lower(a->album), ya = to_lower(b->album);
			return xa != ya ? xa < ya : a->disc_no != b->disc_no ? a->disc_no < b->disc_no : a->track_no < b->track_no;
		}
		case 3:
			return a->duration_ms != b->duration_ms ? a->duration_ms < b->duration_ms
				: to_lower(a->title) < to_lower(b->title);
		case 4: {
			const int x = a->year ? a->year : 9999, y = b->year ? b->year : 9999;
			return x != y ? x < y : to_lower(a->album) < to_lower(b->album);
		}
		case 5:
			return a->play_count != b->play_count ? a->play_count > b->play_count
				: to_lower(a->title) < to_lower(b->title);
		case 6:
			return a->added_at != b->added_at ? a->added_at > b->added_at
				: to_lower(a->title) < to_lower(b->title);
		default:
			return false;
		}
	});
}

void on_song_sort_click(vgui_widget* widget, const vgui_event* event, void* user)
{
	(void)widget;
	if (!event || event->type != VGUI_EVENT_CLICK || !user)
		return;
	auto* shell = static_cast<Shell*>(user);
	shell->song_sort_mode = (shell->song_sort_mode + 1) % 7;
	shell->store.set_song_sort_mode(shell->song_sort_mode);
	persist_now(*shell);
	shell->search_focused = true;
	shell->pending_content_rebuild = true;
}

// ---- 播放控制（中央按钮与键盘快捷键共用同一套逻辑）----
void toggle_playback(Shell& shell)
{
	if (!shell.audio)
		return;
	const music::audio::PlayerState state = shell.audio->snapshot().state;
	if (state == music::audio::PlayerState::Ended && shell.queue.priority_next())
	{
		play_next(shell, true);
		return;
	}
	if (state == music::audio::PlayerState::Stopped ||
		state == music::audio::PlayerState::Error)
	{
		if (shell.queue.current_index() == music::playback::PlayQueue::npos &&
			shell.queue.priority_next())
		{
			play_next(shell, true);
			return;
		}
		// 没有在播：从队列当前位置起播；队列为空则让用户选文件。
		if (!shell.queue.empty())
		{
			std::size_t index = shell.queue.current_index();
			if (index == music::playback::PlayQueue::npos)
				index = 0;
			// 恢复后第一次按播放：继续上次进度；其余情况从头播放。
			shell.resume_seek_armed = true;
			play_queue_index(shell, index);
			return;
		}
		pick_audio_file(shell);
		return;
	}
	shell.audio->toggle_pause();
}

// 相对 seek：±N 毫秒，夹在 [0, duration] 内，并同步进度条。
void seek_relative(Shell& shell, double delta_ms)
{
	if (!shell.audio)
		return;
	const music::audio::Snapshot snap = shell.audio->snapshot();
	if (snap.duration_ms <= 0.0)
		return;
	const double target = std::clamp(snap.position_ms + delta_ms, 0.0, snap.duration_ms);
	if (!shell.audio->seek(target, snap.playback_id))
		return;
	if (shell.seek)
		vgui_widget_set_value(shell.seek, static_cast<float>(target));
	const int seconds = static_cast<int>(std::lround(std::fabs(delta_ms) / 1000.0));
	show_notice(shell, (delta_ms < 0.0 ? "后退 " : "前进 ") +
		std::to_string(seconds) + TZ(" 秒"), 900);
}

// 音量图标按档位切换：静音（0 或已静音）/ 低 / 中 / 高。
void update_volume_icon(Shell& shell)
{
	if (!shell.volume_icon)
		return;
	const float v = shell.muted ? 0.0f : shell.volume_before_mute;
	int glyph = kGlyphVolumeHigh;
	if (v <= 0.001f)
		glyph = kGlyphMute;
	else if (v <= 1.0f / 3.0f)
		glyph = kGlyphVolumeLow;
	else if (v <= 2.0f / 3.0f)
		glyph = kGlyphVolumeMedium;
	vgui_widget_set_text(shell.volume_icon, kSideGlyphs[glyph]);
}

// 音量步进：±step（0..1），同步音量滑块并解除静音标记。
void nudge_volume(Shell& shell, float step)
{
	if (!shell.audio)
		return;
	const float target = std::clamp(shell.audio->snapshot().volume + step, 0.0f, 1.0f);
	shell.audio->set_volume(target);
	shell.muted = false;
	shell.volume_before_mute = target;
	if (shell.volume)
		vgui_widget_set_value(shell.volume, target * 100.0f);
	update_volume_icon(shell);
	show_notice(shell, TZ("音量 ") + std::to_string(
		static_cast<int>(std::lround(target * 100.0f))) + "%", 900);
}

void toggle_mute(Shell& shell)
{
	if (!shell.audio)
		return;
	if (!shell.muted)
	{
		// set_value 会同步触发 on_volume_value（那里会清掉 muted 标记），
		// 所以先记住旧音量，等滑块同步动作做完再落定静音状态。
		const float saved = shell.audio->snapshot().volume;
		shell.audio->set_volume(0.0f);
		if (shell.volume)
			vgui_widget_set_value(shell.volume, 0.0f);
		shell.muted = true;
		shell.volume_before_mute = saved;
		show_notice(shell, "已静音（M 恢复）", 1200);
	}
	else
	{
		const float back = shell.volume_before_mute > 0.001f ? shell.volume_before_mute : 0.8f;
		shell.muted = false;
		shell.audio->set_volume(back);
		if (shell.volume)
			vgui_widget_set_value(shell.volume, back * 100.0f);
		shell.volume_before_mute = back;
		show_notice(shell, "取消静音", 1200);
	}
	update_volume_icon(shell);
}

void on_play_click(vgui_widget* widget, const vgui_event* event, void* user)
{
	(void)widget;
	auto* shell = static_cast<Shell*>(user);
	if (!shell || event->type != VGUI_EVENT_CLICK)
		return;
	toggle_playback(*shell);
}

void on_prev_click(vgui_widget* widget, const vgui_event* event, void* user)
{
	(void)widget;
	auto* shell = static_cast<Shell*>(user);
	if (!shell || !shell->audio || event->type != VGUI_EVENT_CLICK)
		return;
	if (shell->queue.empty())
		return;

	if (shell->shuffle_on)
	{
		// 随机模式的「上一首」按本轮播放历史回退，而不是队列前一行。
		if (!shell->queue.previous_shuffle())
			return;
	}
	else if (!shell->queue.previous())
	{
		shell->queue.set_current(0);
	}
	play_queue_index(*shell, shell->queue.current_index());
}

void on_next_click(vgui_widget* widget, const vgui_event* event, void* user)
{
	(void)widget;
	auto* shell = static_cast<Shell*>(user);
	if (!shell || !shell->audio || event->type != VGUI_EVENT_CLICK)
		return;
	const auto snap = shell->audio->snapshot();
	if (snap.advance_seq != shell->last_advance_seq)
		adopt_engine_advance(*shell, snap);
	play_next(*shell, true);
}

void on_song_activate(vgui_widget* widget, vgui_item_id item, void* user)
{
	(void)widget;
	auto* shell = static_cast<Shell*>(user);
	if (!shell || !shell->audio)
		return;

	const auto raw = reinterpret_cast<std::uintptr_t>(
		vgui_list_get_item_user(shell->song_list, item));
	if (raw == 0)
		return;
	play_queue_index(*shell, static_cast<std::size_t>(raw - 1));
}

// 历史区标题行点击：切换展开/折叠（默认折叠）。借重填缓存失效让下一帧
// update_queue_view 同步列表可见性与标题箭头，本回调不直接碰控件树。
void on_history_toggle_click(vgui_widget* widget, const vgui_event* event, void* user)
{
	(void)widget;
	if (!event || event->type != VGUI_EVENT_CLICK || !user)
		return;
	auto* shell = static_cast<Shell*>(user);
	shell->queue_history_expanded = !shell->queue_history_expanded;
	shell->shown_history_valid = false;
}

// 队列页历史区双击：行 user 同样存队列下标 + 1，跳回那一首播放。
// 注意与 on_song_activate 的区别：必须从传入 widget 取 user（历史是另一张列表）。
void on_history_activate(vgui_widget* widget, vgui_item_id item, void* user)
{
	auto* shell = static_cast<Shell*>(user);
	if (!shell || !shell->audio)
		return;
	const auto raw = reinterpret_cast<std::uintptr_t>(
		vgui_list_get_item_user(widget, item));
	if (raw == 0 || raw - 1 >= shell->queue.size())
		return;
	play_queue_index(*shell, static_cast<std::size_t>(raw - 1));
}

void on_scan_click(vgui_widget* widget, const vgui_event* event, void* user)
{
	(void)widget;
	if (event->type != VGUI_EVENT_CLICK)
		return;
	auto* shell = static_cast<Shell*>(user);
	vgui::file_dialog_options options;
	options.title = "选择音乐文件夹";
	options.accept_label = "扫描此文件夹";
	options.cancel_label = "取消";
	options.allow_many = true;
	Shell* target = shell;
	const bool shown = vgui::select_folder(options,
		[target](const vgui::file_dialog_result& result)
		{
			if (result.failed())
			{
				show_notice(*target, TZ("打开文件夹失败：") + result.error, 4000);
				return;
			}
			if (!result.ok())
				return;
			for (const auto& p : result.paths)
				target->library.add_folder(p);
			target->library.scan_async();
			show_notice(*target, "正在扫描曲库…", 2000);
		});
	if (!shown)
		show_notice(*shell, "系统文件夹对话框不可用", 4000);
}

void on_seek_event(vgui_widget* widget, const vgui_event* event, void* user)
{
	auto* shell = static_cast<Shell*>(user);
	if (!shell || !shell->audio)
		return;

	if (event->type == VGUI_EVENT_MOUSE_DOWN)
	{
		shell->seek_button = event->button;
		shell->pending_seek_ms = -1.0;
		// 事件先于下一帧的 refresh：值属于当前显示的区间，不一定属于
		// 引擎刚转正的新曲。提交的是与该区间一起刷新的 ID。
		shell->seek_playback_id = shell->slider_playback_id;
	}
	else if (event->type == VGUI_EVENT_CANCEL)
	{
		shell->seek_button = 0;
		shell->pending_seek_ms = -1.0;
	}
	else if (event->type == VGUI_EVENT_MOUSE_UP)
	{
		const bool commit = shell->seek_button == 1 && event->button == 1 && shell->seek_playback_id != 0;
		shell->seek_button = 0;
		shell->pending_seek_ms = -1.0;
		if (commit && shell->audio->seek(vgui_widget_get_value(widget), shell->seek_playback_id))
		{
			shell->seek_hold_until = SDL_GetTicks() + 250;
			shell->seek_hold_playback_id = shell->seek_playback_id;
		}
	}
	else if (event->type == VGUI_EVENT_VALUE_CHANGED)
	{
		if (!shell->slider_playback_id ||
			(shell->seek_button && (shell->seek_button != 1 ||
				shell->seek_playback_id != shell->slider_playback_id)))
			return;
		const double value = vgui_widget_get_value(widget);
		if (!shell->seek_button)
		{
			shell->pending_seek_ms = value;
			shell->pending_seek_at = SDL_GetTicks() + 120;
			shell->pending_seek_playback_id = shell->slider_playback_id;
		}
		set_text(shell->time_cur, shell->shown_time_cur, format_time(value));
	}
}

void on_volume_value(vgui_widget* widget, float value, void* user)
{
	(void)widget;
	auto* shell = static_cast<Shell*>(user);
	if (shell && shell->audio)
	{
		shell->audio->set_volume(value / 100.0f);
		// 手动拖过音量后静音标记失效，否则再按 M 会跳回拖动前的旧值。
		shell->muted = false;
		shell->volume_before_mute = value / 100.0f;
		update_volume_icon(*shell);
	}
}

// ---- 页面切换 ----
void on_link_click(vgui_widget* widget, const vgui_event* event, void* user)
{
	(void)widget;
	if (event->type != VGUI_EVENT_CLICK)
		return;
	LinkTarget* t = static_cast<LinkTarget*>(user);
	switch_page(*t->shell, t->page);
}

void on_card_click(vgui_widget* widget, const vgui_event* event, void* user)
{
	(void)widget;
	if (event->type != VGUI_EVENT_CLICK)
		return;
	CardTarget* t = static_cast<CardTarget*>(user);
	Shell* shell = t->shell;
	// 进入该专辑的曲目详情（专辑页原地切换，见 build_albums）；从首页或
	// 艺术家详情点来的卡先切到专辑页，否则当前页根本不会渲染详情。
	shell->album_detail_title = t->title;
	shell->album_detail_artist = t->artist;
	if (shell->current_page != Page::Albums)
		switch_page(*shell, Page::Albums);
	else
		shell->pending_content_rebuild = true;
}

// 导航行三种态：选中（蓝底白字）、悬停（浅一档底色 + 提亮文字）、常态。
// 之前只处理了选中态，鼠标移上去毫无反馈，看起来像"按钮没显示"。
void style_nav_row(const NavRow& r, bool active, bool hovered)
{
	vgui_color bg   = kTransparent;
	vgui_color text = r.text_base;
	vgui_color icon = r.icon_base;

	if (active)
	{
		bg   = kSelection;
		text = pick(kWhite, kAccent);
		icon = kWhite;
	}
	else if (hovered)
	{
		bg   = kHoverBg;
		text = pick(kWhite, kText);
		icon = pick(kWhite, kText);
	}

	vgui_widget_set_background(r.row, bg);
	vgui_widget_set_text_color(r.label, text);
	if (r.icon)
		vgui_widget_set_text_color(r.icon, icon);
}

void set_active_nav(Shell& shell)
{
	for (int i = 0; i < kNavCount; ++i)
	{
		NavRow& r = shell.nav_rows[i];
		if (!r.row)
			continue;
		r.active = (shell.current_page == kNavPages[i]);
		style_nav_row(r, r.active, false);
	}
}

// vgui 的 PANEL 没有内置悬停底色，需要自己接 ENTER/LEAVE。
// 找不到对应行时直接返回，避免动到别的控件。
void apply_nav_hover(Shell& shell, vgui_widget* widget, bool hovered)
{
	for (int i = 0; i < kNavCount; ++i)
	{
		NavRow& r = shell.nav_rows[i];
		if (r.row == widget)
		{
			style_nav_row(r, r.active, hovered);
			return;
		}
	}
	for (NavRow& r : shell.extra_rows)
	{
		if (r.row == widget)
		{
			style_nav_row(r, false, hovered);
			return;
		}
	}
}

// 侧边栏每一行共用：ENTER/LEAVE 做悬停高亮，CLICK 按行自带的 action 分派。
// （on_event 单槽，不能像别的库那样挂两个回调。）
void on_side_row_event(vgui_widget* widget, const vgui_event* event, void* user)
{
	Shell* shell = static_cast<Shell*>(user);
	if (!shell || !event)
		return;

	if (event->type == VGUI_EVENT_ENTER || event->type == VGUI_EVENT_LEAVE)
	{
		apply_nav_hover(*shell, widget, event->type == VGUI_EVENT_ENTER);
		return;
	}
	if (event->type != VGUI_EVENT_CLICK)
		return;

	for (int i = 0; i < kNavCount; ++i)
	{
		if (shell->nav_rows[i].row == widget)
		{
			switch_page(*shell, kNavPages[i]);
			return;
		}
	}

	for (const NavRow& r : shell->extra_rows)
	{
		if (r.row != widget)
			continue;
		if (r.action == 2)
		{
			prompt_new_playlist(*shell);
		}
		else
		{
			if (r.playlist_id != 0)
				shell->selected_playlist_id = r.playlist_id;
			switch_page(*shell, Page::Playlists);
		}
		return;
	}
}

void switch_page(Shell& shell, Page page)
{
	// 离开专辑页时退出详情、重置分批铺卡：下次进来从网格第一批开始，
	// 免得回到专辑页还停在某张专辑的曲目列表、或一次铺满上千张。
	if (page != Page::Albums)
	{
		shell.album_detail_title.clear();
		shell.album_detail_artist.clear();
		shell.album_limit = kAlbumBatch;
	}
	// 离开艺术家页时退出详情；再进来回到艺术家列表。
	if (page != Page::Artists)
		shell.artist_detail_name.clear();
	shell.current_page = page;
	set_active_nav(shell);
	rebuild_content(shell);
	// 页面切换淡入：内容区整体 180ms 淡入（帧循环推进，见 frame）。
	// 「减少动画」开启时跳过（apply_animation_speed 已把样式动画放慢直通）。
	if (!shell.reduce_animations && shell.content)
	{
		vgui_widget_set_opacity(shell.content, 0.0f);
		shell.page_fade_start = SDL_GetTicks();
	}
}

// 图标按钮的开关态：底色 + 字形 tint 一起切（不再有文字颜色可改）。
void style_toggle(vgui_widget* box, vgui_widget* icon, bool on)
{
	vgui_widget_set_background(box, on ? kAccent : kTransparent);
	if (icon)
		vgui_image_set_tint(icon, on ? kWhite : kMuted);
}

// 循环按钮三态：关 / 列表循环 / 单曲循环。后两态都用强调色底，
// 单曲循环额外在按钮右侧亮起一个「1」小角标（字形里塞数字太小看不清）。
void style_repeat(Shell& shell)
{
	const auto mode = shell.repeat_mode;
	const bool on = mode != music::playback::RepeatMode::Off;
	if (shell.repeat_button)
		vgui_widget_set_background(shell.repeat_button,
			on ? kAccent : kTransparent);
	if (shell.repeat_icon)
		vgui_image_set_tint(shell.repeat_icon, on ? kWhite : kMuted);
	if (shell.repeat_badge)
		vgui_widget_set_visible(shell.repeat_badge,
			mode == music::playback::RepeatMode::One ? 1 : 0);
}

void on_toggle_click(vgui_widget* widget, const vgui_event* event, void* user)
{
	if (event->type != VGUI_EVENT_CLICK)
		return;
	auto* shell = static_cast<Shell*>(user);
	if (widget == shell->shuffle_button)
	{
		shell->shuffle_on = !shell->shuffle_on;
		// 开关随机时重开一轮，避免沿用顺序播放留下的历史。
		shell->queue.reset_shuffle();
		style_toggle(widget, shell->shuffle_icon, shell->shuffle_on);
		show_notice(*shell, shell->shuffle_on ? "随机播放：开（一轮不重复）"
			: "随机播放：关", 1800);
	}
	else if (widget == shell->repeat_button)
	{
		using music::playback::RepeatMode;
		switch (shell->repeat_mode)
		{
		case RepeatMode::Off: shell->repeat_mode = RepeatMode::All; break;
		case RepeatMode::All: shell->repeat_mode = RepeatMode::One; break;
		default: shell->repeat_mode = RepeatMode::Off; break;
		}
		style_repeat(*shell);
		const char* text = "列表循环：关";
		if (shell->repeat_mode == RepeatMode::All)
			text = "列表循环：开";
		else if (shell->repeat_mode == RepeatMode::One)
			text = "单曲循环";
		show_notice(*shell, text, 1500);
	}
	if (widget == shell->shuffle_button || widget == shell->repeat_button)
		persist_now(*shell);
}

// 把待处理的搜索词真正应用（重建歌曲页列表）。
void apply_search(Shell& shell)
{
	shell.search_pending_at = 0;
	if (shell.search_pending == shell.search_query)
		return;
	shell.search_query = shell.search_pending;
	shell.search_raw = shell.search_pending_raw;
	if (shell.current_page == Page::Songs)
	{
		shell.pending_search_refresh = true;
	}
	else if (shell.current_page == Page::Albums)
	{
		// 专辑页也吃搜索词过滤；换了搜索条件后原来打开的专辑详情不再对应，
		// 一并退回网格第一批。
		shell.album_detail_title.clear();
		shell.album_detail_artist.clear();
		shell.album_limit = kAlbumBatch;
		shell.pending_content_rebuild = true;
	}
	else if (shell.current_page == Page::Artists)
	{
		// 艺术家列表同样按搜索词过滤；条件变化后退出详情回列表。
		shell.artist_detail_name.clear();
		shell.pending_content_rebuild = true;
	}
}

void on_search_text(vgui_widget* widget, const char* text, void* user)
{
	(void)widget;
	auto* shell = static_cast<Shell*>(user);
	const std::string raw(text ? text : "");
	shell->search_pending = to_lower(raw);
	shell->search_pending_raw = raw;
	shell->search_pending_at = SDL_GetTicks();
	if (shell->search_pending.empty())
		apply_search(*shell);   // 清空立即生效，不必等防抖
}

void on_search_event(vgui_widget*, const vgui_event* event, void* user)
{
	auto& shell = *static_cast<Shell*>(user);
	// 编辑框消费回车和 Esc，不会再交给窗口快捷键。
	if (event->type == VGUI_EVENT_SUBMIT)
		apply_search(shell);
	else if (event->type == VGUI_EVENT_CANCEL)
		clear_search_or_selection(shell);
}

void on_demo_activate(vgui_widget* widget, vgui_item_id item, void* user)
{
	auto* shell = static_cast<Shell*>(user);
	const char* title = vgui_list_get_item_text(widget, item);
	show_notice(*shell, std::string("示例曲目「") + (title ? title : "") +
		"」（曲库 M3 接入后可播放）", 2500);
}

// ---- 曲目右键菜单 ----
// 撤销的记录函数定义在 open_track_menu 之前，这里先声明（移除动作发生在
// 菜单回调里，要赶在 remove 之前把位置记下来）。
void open_tag_dialog(Shell& shell, std::uint64_t track_id);
void remember_queue_removal(Shell& shell, std::size_t index);
void remember_queue_removals(Shell& shell, const std::vector<std::size_t>& indices);
void remember_playlist_removals(Shell& shell, const std::vector<std::size_t>& indices);
void remember_playlist_removal(Shell& shell, std::size_t index,
	const std::string& title);

// 菜单是 context 级控件（不挂在 root 下），因此每次打开都重建一份，
// 既避免配色过期，也不用担心重建 UI 时留下悬空菜单。
enum TrackMenuCmd
{
	kMenuPlay = 1,
	kMenuPlayNext,
	kMenuAddQueue,
	kMenuRemoveQueue,
	kMenuCopyPath,
	kMenuInfo,
	kMenuRelocate,
	kMenuFavorite,
	kMenuRemovePlaylist,
	kMenuEditTags,
	// 「添加到歌单」的菜单项用 100 + 歌单 id 编码，避免维护动态枚举。
	kMenuAddPlaylistBase = 100,
};

// 「重新定位」：缺失曲目指到文件的新位置。比「删掉记录重新扫描」友好——
// 入库时间、播放次数、歌单归属、历史记录都跟着新路径走。
//
// 选了新文件后要同时改三处：曲库记录（重析元数据）、歌单/历史/会话队列
// （旧路径），只改曲库会让歌单下次打开又是缺的。
void show_relocation_result(Shell& shell, const std::string& message, vgui_toast_level level)
{
	// 独立于播放栏；扫描完成或解码出错不会覆盖定位的结果。
	if (shell.relocation_toast)
		vgui_toast_dismiss(shell.ui, shell.relocation_toast);
	const vgui_toast_options options{ VGUI_TOAST_TOP_RIGHT, level, 4.5f };
	shell.relocation_toast = vgui_toast_show(shell.ui, message.c_str(), &options);
}

void relocate_track(Shell& shell, const std::string& old_path,
	const std::string& title)
{
	if (!shell.ui || old_path.empty())
		return;

	vgui::file_dialog_options options;
	options.title = TZ("重新定位：") + title;
	options.accept_label = "重新定位";
	options.cancel_label = "取消";
	// 从旧路径所在目录开始找：文件多是被整体搬家或在同一棵树下改名。
	std::error_code ec;
	const std::filesystem::path old_file =
		music::library::path_from_utf8(old_path);
	if (std::filesystem::is_directory(old_file.parent_path(), ec))
		options.default_location =
			music::library::path_to_utf8(old_file.parent_path());
	options.filters = {
		{ "音频文件", "*.mp3;*.flac;*.wav;*.ogg;*.oga;*.opus;*.mid;*.midi" },
		{ "所有文件", "*" },
	};

	Shell* target = &shell;
	const bool shown = vgui::open_file(options,
		[target, old_path, title](const vgui::file_dialog_result& result)
		{
			if (result.failed())
			{
				show_relocation_result(*target, TZ("重新定位失败：") + result.error, VGUI_TOAST_ERROR);
				return;
			}
			if (!result.ok())
				return;
			const std::string new_path = result.path();
			if (new_path == old_path)
				return;
			std::string error;
			if (!target->library.relocate(old_path, new_path, &error))
			{
				show_relocation_result(*target, TZ("重新定位失败：") + error, VGUI_TOAST_ERROR);
				return;
			}
			// 曲库主文件已保存，再迁移歌单、历史和队列引用。
			target->store.replace_path(old_path, new_path);
			target->queue.replace_path(old_path, new_path);
			if (persist_now(*target))
				show_relocation_result(*target, TZ("已重新定位：") + title, VGUI_TOAST_SUCCESS);
			else
				show_relocation_result(*target, "已定位，播放数据未保存", VGUI_TOAST_WARNING);
			target->pending_ui_rebuild = true;
		});
	if (!shown)
		show_relocation_result(shell, "系统文件对话框不可用", VGUI_TOAST_ERROR);
}

void on_track_menu_activate(vgui_widget* menu, vgui_item_id item, void* user)
{
	auto* shell = static_cast<Shell*>(user);
	if (!shell)
		return;
	const auto raw = reinterpret_cast<std::intptr_t>(
		vgui_menu_get_item_user(menu, item));
	const MenuTarget t = shell->menu_target;

	if (raw >= kMenuAddPlaylistBase && !t.path.empty())
	{
		const auto id = static_cast<std::uint64_t>(raw - kMenuAddPlaylistBase);
		const bool batch = t.paths.size() > 1;
		const int added = shell->store.add_tracks(id,
			batch ? t.paths : std::vector<std::string>{ t.path });
		const auto* pl = shell->store.find_playlist(id);
		const std::string name = pl ? pl->name : "歌单";
		if (added > 0)
		{
			persist_now(*shell);
			show_notice(*shell, TZ("已加入「") + name + TZ("」：") +
				(batch ? std::to_string(added) + TZ(" 首") : t.title), 2200);
		}
		else
		{
			show_notice(*shell, TZ("「") + name + (batch ? TZ("」里已经有这些了") : TZ("」里已经有这首了")), 2200);
		}
		// 加入歌单只影响那个歌单本身：当前页面的列表没有任何变化，
		// 整页重建会让右键所在列表跳回顶部。仅当正看着歌单页（左侧
		// 列表的曲目计数需要刷新）才重建。
		if (shell->current_page == Page::Playlists)
			shell->pending_content_rebuild = true;
		return;
	}

	const auto cmd = static_cast<TrackMenuCmd>(raw);
	switch (cmd)
	{
	case kMenuPlay:
		if (t.paths.size() > 1 && t.queue_index == music::playback::PlayQueue::npos)
		{
			// 歌曲页/歌单页多选播放：按选区顺序整批入队，从被点那首开始。
			shell->queue.clear();
			std::size_t start = 0;
			for (std::size_t i = 0; i < t.paths.size(); ++i)
			{
				if (t.paths[i] == t.path && start == 0)
					start = i;
				shell->queue.add(t.paths[i]);
			}
			play_queue_index(*shell, start);
		}
		else if (t.queue_index != music::playback::PlayQueue::npos)
			play_queue_index(*shell, t.queue_index);
		else if (!t.path.empty())
		{
			// 曲库里的曲目（尚未入队）：直接入队并播放。
			shell->queue.clear();
			shell->queue.add(t.path);
			play_queue_index(*shell, 0);
		}
		break;

	case kMenuPlayNext:
		if (!t.path.empty())
		{
			if (shell->audio)
			{
				const auto snap = shell->audio->snapshot();
				if (snap.advance_seq != shell->last_advance_seq)
					adopt_engine_advance(*shell, snap);
			}
			if (t.paths.size() > 1)
			{
				for (const auto& p : t.paths)
					shell->queue.enqueue_next(p);
			}
			else
			{
				shell->queue.enqueue_next(t.path);
			}
			push_next_to_engine(*shell);
			show_notice(*shell, TZ("已加入下一首队列：") +
				(t.paths.size() > 1 ? std::to_string(t.paths.size()) + TZ(" 首") : t.title), 2000);
		}
		break;

	case kMenuAddQueue:
		if (!t.path.empty())
		{
			if (t.paths.size() > 1)
			{
				for (const auto& p : t.paths)
					shell->queue.add(p);
				show_notice(*shell, TZ("已加入队列：") + std::to_string(t.paths.size()) + TZ(" 首"), 2000);
			}
			else
			{
				shell->queue.add(t.path);
				show_notice(*shell, TZ("已加入队列：") + t.title, 2000);
			}
		}
		break;

	case kMenuRemoveQueue:
		if (t.queue_indices.size() > 1)
		{
			const bool was_current = !shell->queue.playing_priority() &&
				std::find(t.queue_indices.begin(), t.queue_indices.end(),
					shell->queue.current_index()) != t.queue_indices.end();
			const std::size_t first = t.queue_indices.front();
			remember_queue_removals(*shell, t.queue_indices);
			for (std::size_t i = t.queue_indices.size(); i-- > 0;)
				shell->queue.remove(t.queue_indices[i]);
			if (shell->queue.empty() && !shell->queue.playing_priority())
			{
				if (shell->audio)
					shell->audio->stop();
			}
			else if (was_current)
			{
				play_queue_index(*shell, std::min(first, shell->queue.size() - 1));
			}
			show_notice(*shell, TZ("已从队列移除 ") + std::to_string(t.queue_indices.size()) + TZ(" 首"), 2200);
		}
		else if (t.queue_index != music::playback::PlayQueue::npos)
		{
			const bool was_current = !shell->queue.playing_priority() &&
				t.queue_index == shell->queue.current_index();
			remember_queue_removal(*shell, t.queue_index);
			shell->queue.remove(t.queue_index);
			if (shell->queue.empty() && !shell->queue.playing_priority())
			{
				if (shell->audio)
					shell->audio->stop();
			}
			else if (was_current)
			{
				// 移除正在播放的那首：顺位播放下一个，避免「在放但不在队列」。
				play_queue_index(*shell,
					std::min(t.queue_index, shell->queue.size() - 1));
			}
			show_notice(*shell, TZ("已从队列移除：") + t.title, 2200);
		}
		break;

	case kMenuCopyPath:
		if (t.paths.size() > 1)
		{
			std::string joined;
			for (const auto& p : t.paths)
			{
				if (!joined.empty())
					joined += "\n";
				joined += p;
			}
			if (SDL_SetClipboardText(joined.c_str()))
				show_notice(*shell, TZ("已复制 ") + std::to_string(t.paths.size()) + TZ(" 条文件路径"), 2000);
		}
		else if (!t.path.empty() && SDL_SetClipboardText(t.path.c_str()))
			show_notice(*shell, "已复制文件路径", 2000);
		break;

	case kMenuInfo:
	{
		std::string info = t.title;
		if (!t.detail.empty())
			info += " · " + t.detail;
		if (!t.path.empty())
			info += " · " + t.path;
		else
			info += " · 示例数据（M3 接入后可用）";
		// 输出信息（P2）：采样率 / 声道 / 比特率。
		if (const auto* track = shell->library.find_by_path(t.path))
		{
			if (const std::string params = audio_info_text(*track);
				!params.empty())
				info += " · " + params;
		}
		show_notice(*shell, info, 5000);
		break;
	}

	case kMenuRelocate:
		if (!t.path.empty())
			relocate_track(*shell, t.path, t.title);
		break;

	case kMenuEditTags:
		// 编辑只作用于右键那首（多选时不批量改标签）。
		if (const auto* track = shell->library.find_by_path(t.path))
			open_tag_dialog(*shell, track->id);
		break;

	case kMenuFavorite:
		if (t.paths.size() > 1)
		{
			// 多选收藏只加入不取消（语义见菜单文案处理）。
			const int added = shell->store.add_tracks(shell->store.favorite_id(), t.paths);
			persist_now(*shell);
			show_notice(*shell, added > 0
				? TZ("已加入「我喜欢的音乐」：") + std::to_string(added) + TZ(" 首")
				: "已全部在「我喜欢的音乐」里", 2000);
			if (shell->current_page == Page::Playlists)
				shell->pending_content_rebuild = true;
		}
		else if (!t.path.empty())
		{
			const bool added = shell->store.toggle_favorite(t.path);
			persist_now(*shell);
			show_notice(*shell, added ? "已加入「我喜欢的音乐」" : "已取消收藏",
				2000);
			// 同加入歌单：列表内容不变，仅在歌单页（计数可见）时重建，
			// 其它页面保持滚动位置不动。
			if (shell->current_page == Page::Playlists)
				shell->pending_content_rebuild = true;
		}
		break;

	case kMenuRemovePlaylist:
		if (t.playlist_indices.size() > 1 && shell->selected_playlist_id != 0)
		{
			remember_playlist_removals(*shell, t.playlist_indices);
			std::size_t removed = 0;
			for (std::size_t i = t.playlist_indices.size(); i-- > 0;)
			{
				if (shell->store.remove_track(shell->selected_playlist_id, t.playlist_indices[i]))
					++removed;
			}
			if (removed > 0)
			{
				persist_now(*shell);
				show_notice(*shell, TZ("已从歌单移除 ") + std::to_string(removed) + TZ(" 首"), 2200);
				shell->pending_content_rebuild = true;
			}
			else
			{
				shell->undo = {};
			}
		}
		else if (shell->selected_playlist_id != 0)
		{
			remember_playlist_removal(*shell, t.playlist_index, t.title);
			if (shell->store.remove_track(shell->selected_playlist_id,
				t.playlist_index))
			{
				persist_now(*shell);
				show_notice(*shell, TZ("已从歌单移除：") + t.title, 2200);
				shell->pending_content_rebuild = true;
			}
			else
			{
				shell->undo = {};
			}
		}
		break;

	default:
		break;
	}
}

// ---- 撤销移除（Ctrl+Z）----
// 移除前记下位置与路径，撤销时原位放回。只保留最近一次：连续误删的概率
// 很低，维护完整撤销栈的复杂度不划算。
using UndoKind = Shell::UndoAction::Kind;

void remember_queue_removal(Shell& shell, std::size_t index)
{
	if (index >= shell.queue.size())
		return;
	const auto& t = shell.queue.at(index);
	shell.undo = {};
	shell.undo.kind = UndoKind::QueueTrack;
	shell.undo.index = index;
	shell.undo.path = t.path;
	shell.undo.title = t.title;
}

void remember_playlist_removal(Shell& shell, std::size_t index,
	const std::string& title)
{
	const auto* pl = shell.store.find_playlist(shell.selected_playlist_id);
	if (!pl || index >= pl->paths.size())
		return;
	shell.undo = {};
	shell.undo.kind = UndoKind::PlaylistTrack;
	shell.undo.playlist_id = pl->id;
	shell.undo.index = index;
	shell.undo.path = pl->paths[index];
	shell.undo.title = title;
}

void remember_queue_removals(Shell& shell, const std::vector<std::size_t>& indices)
{
	shell.undo = {};
	shell.undo.kind = UndoKind::QueueTrack;
	for (const std::size_t index : indices)
	{
		if (index >= shell.queue.size())
			continue;
		const auto& t = shell.queue.at(index);
		if (shell.undo.title.empty())
			shell.undo.title = t.title;
		shell.undo.removed.emplace_back(index, t.path);
	}
	if (shell.undo.removed.empty())
		shell.undo.kind = UndoKind::None;
}

void remember_playlist_removals(Shell& shell, const std::vector<std::size_t>& indices)
{
	const auto* pl = shell.store.find_playlist(shell.selected_playlist_id);
	if (!pl)
		return;
	shell.undo = {};
	shell.undo.kind = UndoKind::PlaylistTrack;
	shell.undo.playlist_id = pl->id;
	for (const std::size_t index : indices)
	{
		if (index >= pl->paths.size())
			continue;
		if (shell.undo.title.empty())
			shell.undo.title = display_title(shell, pl->paths[index]);
		shell.undo.removed.emplace_back(index, pl->paths[index]);
	}
	if (shell.undo.removed.empty())
		shell.undo.kind = UndoKind::None;
}

void remember_playlist_deleted(Shell& shell, const music::playback::Playlist& pl)
{
	shell.undo = {};
	shell.undo.kind = UndoKind::Playlist;
	shell.undo.playlist = pl;
}

void remember_playlist_cleared(Shell& shell, const music::playback::Playlist& pl)
{
	shell.undo = {};
	shell.undo.kind = UndoKind::PlaylistClear;
	shell.undo.playlist_id = pl.id;
	shell.undo.playlist = pl;   // 快照里带清空前的完整曲目顺序
}

void undo_last(Shell& shell)
{
	if (shell.undo.kind == UndoKind::None)
	{
		show_notice(shell, "没有可撤销的操作", 1800);
		return;
	}
	const Shell::UndoAction action = shell.undo;
	shell.undo = {};

	switch (action.kind)
	{
	case UndoKind::QueueTrack:
	{
		if (!action.removed.empty())
		{
			for (const auto& [index, path] : action.removed)
				shell.queue.insert(std::min(index, shell.queue.size()), path);
			show_notice(shell, TZ("已撤销批量移除：") + std::to_string(action.removed.size()) +
				TZ(" 首"), 2200);
			break;
		}
		const std::size_t at = std::min(action.index, shell.queue.size());
		shell.queue.insert(at, action.path);
		show_notice(shell, TZ("已撤销移除：") + action.title, 2200);
		break;
	}
	case UndoKind::PlaylistTrack:
	{
		const auto* pl = shell.store.find_playlist(action.playlist_id);
		const std::string name = pl ? pl->name : "歌单";
		if (!action.removed.empty())
		{
			std::size_t restored = 0;
			for (const auto& [index, path] : action.removed)
			{
				if (shell.store.insert_track(action.playlist_id, index, path))
					++restored;
			}
			if (restored > 0)
			{
				persist_now(shell);
				show_notice(shell, TZ("已恢复 ") + std::to_string(restored) +
					TZ(" 首到「") + name + TZ("」"), 2500);
				shell.pending_content_rebuild = true;
			}
			else
			{
				show_notice(shell, TZ("「") + name + TZ("」已不存在或已包含这些曲目"), 2500);
			}
			break;
		}
		if (!shell.store.insert_track(action.playlist_id, action.index,
			action.path))
		{
			show_notice(shell, TZ("「") + name + TZ("」已不存在或已包含这首"), 2500);
			return;
		}
		persist_now(shell);
		show_notice(shell, TZ("已撤销移除：") + action.title, 2200);
		shell.pending_content_rebuild = true;
		break;
	}
	case UndoKind::Playlist:
	{
		const music::playback::Playlist snap = action.playlist;
		if (!shell.store.restore_playlist(snap))
		{
			show_notice(shell, "恢复歌单失败（可能已存在同名歌单）", 2500);
			return;
		}
		persist_now(shell);
		shell.selected_playlist_id = snap.id;
		show_notice(shell, TZ("已恢复歌单「") + snap.name + TZ("」"), 2500);
		shell.current_page = Page::Playlists;
		shell.pending_ui_rebuild = true;
		break;
	}
	case UndoKind::PlaylistClear:
	{
		const auto* pl = shell.store.find_playlist(action.playlist_id);
		if (!pl)
		{
			show_notice(shell, TZ("「") + action.playlist.name + TZ("」已不存在，无法恢复曲目"),
				2500);
			return;
		}
		if (!shell.store.restore_tracks(action.playlist_id, action.playlist.paths))
		{
			show_notice(shell, "恢复曲目失败", 2500);
			return;
		}
		persist_now(shell);
		show_notice(shell, TZ("已恢复「") + action.playlist.name + TZ("」的 ") +
			std::to_string(action.playlist.paths.size()) + TZ(" 首曲目"), 2500);
		shell.pending_content_rebuild = true;
		break;
	}
	default:
		break;
	}
}

// 右键菜单的批量目标：被点行已在多选区且选区多于一行时返回全部选区行 user，
// 否则只返回被点行（选区外单曲右键按单曲处理）。
std::vector<std::uintptr_t> selected_item_users(vgui_widget* list, vgui_item_id clicked)
{
	const auto clicked_user = reinterpret_cast<std::uintptr_t>(vgui_list_get_item_user(list, clicked));
	std::vector<std::uintptr_t> users;
	bool clicked_selected = false;
	const int n = vgui_list_get_selected_count(list);
	for (int i = 0; i < n; ++i)
	{
		const vgui_item_id item = vgui_list_get_selected(list, i);
		if (!item)
			continue;
		const auto u = reinterpret_cast<std::uintptr_t>(vgui_list_get_item_user(list, item));
		if (u == 0)
			continue;
		users.push_back(u);
		if (u == clicked_user)
			clicked_selected = true;
	}
	if (!clicked_selected || users.size() < 2)
		return { clicked_user };
	return users;
}

void open_track_menu(Shell& shell, vgui_widget* anchor, float local_x, float local_y,
	MenuTarget target)
{
	if (!shell.ui || !anchor)
		return;
	shell.menu_target = std::move(target);
	if (shell.track_menu)
	{
		vgui_menu_close(shell.track_menu);
		vgui_widget_destroy(shell.track_menu);
		shell.track_menu = nullptr;
	}

	vgui_widget* menu = vgui_widget_create(shell.ui, VGUI_MENU, nullptr);
	if (!menu)
		return;
	shell.track_menu = menu;

	const bool has_file = !shell.menu_target.path.empty();
	auto add = [&](const char* text, std::intptr_t cmd, bool enabled)
	{
		const vgui_item_id id = vgui_menu_add_item(menu, text);
		vgui_menu_set_item_user(menu, id,
			reinterpret_cast<void*>(cmd));
		if (!enabled)
			vgui_menu_set_item_enabled(menu, id, 0);
		return id;
	};

	add("播放", kMenuPlay, has_file);
	add("加入下一首队列", kMenuPlayNext, has_file);
	add("添加到队列", kMenuAddQueue, has_file);
	vgui_menu_add_separator(menu);
	const bool favorite = has_file && shell.store.is_favorite(shell.menu_target.path);
	// 多选时收藏只做「加入」（逐首 toggle 会把已收藏的翻成取消），故固定加入文案。
	const bool batch_favorite = shell.menu_target.paths.size() > 1;
	add(batch_favorite || !favorite ? "加入「我喜欢的音乐」" : "取消收藏", kMenuFavorite, has_file);
	// 平铺展示歌单（不用子菜单，避免 context 级菜单的生命周期问题）。
	int shown = 0;
	for (const auto& pl : shell.store.playlists())
	{
		if (shown++ >= 8)
			break;
		const std::string label = TZ("加入歌单 · ") + pl.name;
		add(label.c_str(), kMenuAddPlaylistBase +
			static_cast<std::intptr_t>(pl.id), has_file);
	}
	vgui_menu_add_separator(menu);
	if (shell.menu_target.queue_index != music::playback::PlayQueue::npos)
		add("从队列移除", kMenuRemoveQueue, true);
	if (shell.menu_target.playlist_index != static_cast<std::size_t>(-1))
	{
		// 智能歌单曲目按规则生成，没有可手动移除的项。
		const auto* sel_pl = shell.store.find_playlist(shell.selected_playlist_id);
		if (!(sel_pl && sel_pl->smart))
			add("从歌单移除", kMenuRemovePlaylist, true);
	}
	add("复制文件路径", kMenuCopyPath, has_file);
	// 只有「曲库里有记录但文件不见了」的曲目才需要重新定位；外部文件
	// （不在曲库里）改路径没有意义。
	const music::library::Track* lib_track = has_file
		? shell.library.find_by_path(shell.menu_target.path) : nullptr;
	if (lib_track && !lib_track->missing)
		add("编辑标签…", kMenuEditTags, true);
	if (lib_track && lib_track->missing)
		add("重新定位…", kMenuRelocate, true);
	vgui_menu_add_separator(menu);
	add("歌曲信息", kMenuInfo, true);

	vgui_menu_on_activate(menu, on_track_menu_activate, &shell);
	// open_for 会把菜单夹在窗口内，避免贴边时被裁掉。
	vgui_menu_open_for(menu, anchor, local_x, local_y);
}

// 队列列表行：item 的 user 存的是 index+1，据此拿到真实文件路径。
void on_queue_context(vgui_widget* widget, const vgui_event* event, void* user)
{
	if (!event || event->type != VGUI_EVENT_MOUSE_DOWN || event->button != 3 || !event->item)
		return;
	auto* shell = static_cast<Shell*>(user);
	const auto raw = reinterpret_cast<std::uintptr_t>(
		vgui_list_get_item_user(widget, event->item));
	if (raw == 0 || raw > shell->queue.size())
		return;

	MenuTarget t;
	t.queue_index = raw - 1;
	const music::playback::Track& track = shell->queue.at(t.queue_index);
	t.title = track.title;
	t.path = track.path;
	t.detail = track.path;
	for (const std::uintptr_t u : selected_item_users(widget, event->item))
	{
		const std::size_t index = static_cast<std::size_t>(u - 1);
		if (index < shell->queue.size())
			t.queue_indices.push_back(index);
	}
	std::sort(t.queue_indices.begin(), t.queue_indices.end());
	t.queue_indices.erase(std::unique(t.queue_indices.begin(), t.queue_indices.end()), t.queue_indices.end());
	for (const std::size_t index : t.queue_indices)
		t.paths.push_back(shell->queue.at(index).path);
	open_track_menu(*shell, widget, event->x, event->y, std::move(t));
}

// 歌曲页（示例数据）行：没有文件路径，只有标题与「艺术家 · 专辑 · 时长」。
void on_demo_context(vgui_widget* widget, const vgui_event* event, void* user)
{
	if (!event || event->type != VGUI_EVENT_MOUSE_DOWN || event->button != 3 || !event->item)
		return;
	auto* shell = static_cast<Shell*>(user);
	const char* text = vgui_list_get_item_text(widget, event->item);
	const char* detail = vgui_list_get_item_detail(widget, event->item);
	MenuTarget t;
	t.title = text ? text : "";
	t.detail = detail ? detail : "";
	open_track_menu(*shell, widget, event->x, event->y, std::move(t));
}

// Ctrl+L：跳到队列页并定位当前播放行。
void locate_current(Shell& shell)
{
	const std::size_t current = shell.queue.current_index();
	if (current == music::playback::PlayQueue::npos)
	{
		show_notice(shell, "当前没有正在播放的歌曲", 2000);
		return;
	}
	if (shell.current_page != Page::Queue)
		switch_page(shell, Page::Queue);
	if (!shell.song_list)
		return;
	const vgui_item_id item =
		vgui_list_get_item_at(shell.song_list, static_cast<int>(current));
	if (!item)
		return;
	vgui_list_clear_selection(shell.song_list);
	vgui_list_select(shell.song_list, item, 1);
	vgui_list_scroll_to_item(shell.song_list, item, VGUI_SCROLL_ALIGN_CENTER);
	vgui_set_focus(shell.ui, shell.song_list);
}

// Esc：优先清空搜索，否则取消列表选择。
void clear_search_or_selection(Shell& shell)
{
	if (!shell.search_query.empty() || !shell.search_pending.empty() ||
		!shell.search_pending_raw.empty())
	{
		shell.search_query.clear();
		shell.search_raw.clear();
		shell.search_pending.clear();
		shell.search_pending_raw.clear();
		shell.search_pending_at = 0;
		if (shell.search_edit)
		{
			vgui_set_focus(shell.ui, nullptr);
			vgui_edit_set_text(shell.search_edit, "");
		}
		if (shell.current_page == Page::Songs)
		{
			// 等输入或点击事件分发结束再销毁旧结果。
			shell.pending_search_refresh = true;
		}
		else if (shell.current_page == Page::Albums)
		{
			shell.album_detail_title.clear();
			shell.album_detail_artist.clear();
			shell.album_limit = kAlbumBatch;
			shell.pending_content_rebuild = true;
		}
		else if (shell.current_page == Page::Artists)
		{
			shell.artist_detail_name.clear();
			shell.pending_content_rebuild = true;
		}
		return;
	}
	if (shell.song_list)
		vgui_list_clear_selection(shell.song_list);
}

// ---- 组件 ----
vgui_widget* make_album_card(vgui_widget* parent, Shell& shell, const DemoAlbum& album, float size)
{
	vgui_widget* card = vgui_widget_add(parent, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(card, VGUI_LAYOUT_COLUMN);
	vgui_widget_set_align_items(card, VGUI_ALIGN_CENTER);
	vgui_widget_set_gap(card, 8.0f);
	vgui_widget_set_size(card, size, 0.0f);

	vgui_widget* art = vgui_widget_add(card, VGUI_PANEL, nullptr);
	vgui_widget_set_size(art, size, size);
	vgui_widget_set_rounding(art, kRadiusCover);
	vgui_widget_set_background(art, album.art);

	vgui_widget* t = add_label(card, album.title, 14.0f, kText);
	vgui_widget_set_max_size(t, size, 0.0f);
	add_label(card, (std::string(album.artist) + " · " + album.year).c_str(),
		12.0f, kMuted);

	CardTarget* ct = new CardTarget{ &shell, album.title, album.artist };
	// demo 卡同样要入回收容器：首页每次重建都 new 一份，不收会缓慢泄漏。
	shell.album_card_targets.emplace_back(ct);
	vgui_widget_on_event(card, on_card_click, ct);
	return card;
}

// 由标题哈希得到稳定的封面底色（暂无真实封面，先用柔和纯色占位）。
static vgui_color album_color(const std::string& key)
{
	std::uint32_t h = 2166136261u;
	for (unsigned char c : key)
	{
		h ^= c;
		h *= 16777619u;
	}
	const float hue = static_cast<float>(h % 360) / 360.0f;
	const float s = 0.42f, l = 0.55f;
	const float c = (1.0f - std::fabs(2.0f * l - 1.0f)) * s;
	const float x = c * (1.0f - std::fabs(std::fmod(hue * 6.0f, 2.0f) - 1.0f));
	const float m = l - c / 2.0f;
	float r, g, b;
	if (hue < 1.0f / 6)      { r = c; g = x; b = 0; }
	else if (hue < 2.0f / 6) { r = x; g = c; b = 0; }
	else if (hue < 3.0f / 6) { r = 0; g = c; b = x; }
	else if (hue < 4.0f / 6) { r = 0; g = x; b = c; }
	else if (hue < 5.0f / 6) { r = x; g = 0; b = c; }
	else                      { r = c; g = 0; b = x; }
	const int R = static_cast<int>((r + m) * 255.0f + 0.5f);
	const int G = static_cast<int>((g + m) * 255.0f + 0.5f);
	const int B = static_cast<int>((b + m) * 255.0f + 0.5f);
	return static_cast<vgui_color>(0xFF000000u |
		(static_cast<std::uint32_t>(R) << 16) |
		(static_cast<std::uint32_t>(G) << 8) |
		static_cast<std::uint32_t>(B));
}

// 真实专辑卡：有缩略图时叠 VGUI_IMAGE，没有则保留哈希底色 + ♪。
vgui_widget* make_album_card(vgui_widget* parent, Shell& shell,
	const music::library::AlbumRef& album, float size)
{
	vgui_widget* card = vgui_widget_add(parent, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(card, VGUI_LAYOUT_COLUMN);
	vgui_widget_set_align_items(card, VGUI_ALIGN_CENTER);
	vgui_widget_set_gap(card, 8.0f);
	vgui_widget_set_size(card, size, 0.0f);

	vgui_widget* art = vgui_widget_add(card, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(art, VGUI_LAYOUT_COLUMN);
	vgui_widget_set_align_items(art, VGUI_ALIGN_CENTER);
	vgui_widget_set_justify(art, VGUI_JUSTIFY_CENTER);
	vgui_widget_set_padding(art, 0.0f, 0.0f, 0.0f, 0.0f);
	vgui_widget_set_gap(art, 0.0f);
	vgui_widget_set_size(art, size, size);
	vgui_widget_set_rounding(art, kRadiusCover);
	vgui_widget_set_background(art, album_color(album.title));

	// CPU 缩略图纹理必须挂在显式的 VGUI_IMAGE 上（PANEL 只画底色）。
	if (vgui_texture* tex = cover_texture(shell, album.cover))
	{
		vgui_widget* img = vgui_widget_add(art, VGUI_IMAGE, nullptr);
		vgui_widget_set_size(img, size, size);
		vgui_widget_set_rounding(img, kRadiusCover);
		vgui_image_set_texture(img, tex);
		vgui_image_set_fit(img, VGUI_IMAGE_FIT_COVER);
		vgui_widget_set_border(img, kTransparent, 0.0f);
		vgui_widget_set_input_enabled(img, 0);
	}
	else
	{
		add_label(art, "♪", 28.0f, kAccent);
	}

	vgui_widget* t = add_label(card, album.title.c_str(), 14.0f, kText);
	vgui_widget_set_max_size(t, size, 0.0f);
	vgui_widget* sub = add_label(card, album.artist.c_str(), 12.0f, kMuted);

	// 子控件必须关掉输入，否则 hit-test 停在图片/文字上，卡片的 PANEL
	// 收不到 CLICK（与侧边栏导航行同一个坑）。
	vgui_widget_set_input_enabled(art, 0);
	vgui_widget_set_input_enabled(t, 0);
	vgui_widget_set_input_enabled(sub, 0);

	CardTarget* ct = new CardTarget{ &shell, album.title, album.artist };
	shell.album_card_targets.emplace_back(ct);
	vgui_widget_on_event(card, on_card_click, ct);
	return card;
}

// third_align 控制第三列（播放次数 / 专辑）的对齐：
// 最近播放的「播放次数」右对齐，最近添加的「专辑」跟艺术家一样左对齐。
vgui_widget* add_table_row(vgui_widget* parent, const char* cols[4], bool header,
	float third_align = 0.0f)
{
	vgui_widget* row = vgui_widget_add(parent, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(row, VGUI_LAYOUT_ROW);
	vgui_widget_set_align_items(row, VGUI_ALIGN_CENTER);
	vgui_widget_set_size(row, 0.0f, header ? 36.0f : 44.0f);
	vgui_widget_set_padding(row, 12.0f, 8.0f, 12.0f, 8.0f);
	// vgui 只有整圈边框，没有单边边框；用 1px 分隔线（add_hairline）
	// 才能做出设计稿里「只有横线、没有网格」的表格。
	vgui_widget_set_background(row, kTransparent);
	vgui_widget_set_border(row, kTransparent, 0.0f);

	auto col = [&](const char* text, float grow, float fixed, vgui_color color, float align)
	{
		vgui_widget* l = add_label(row, text, header ? 12.0f : 14.0f, color);
		if (fixed > 0.0f)
			vgui_widget_set_size(l, fixed, 0.0f);
		else
		{
			// grow 只在「剩余空间」上按比例分配；若列宽跟着文字固有宽度走，
			// 每行的列起点都会随内容漂移，看起来就像居中/右对齐。给一个 1px
			// 的基准宽度后，列宽只由 grow 比例决定，跨行严格对齐。
			vgui_widget_set_size(l, 1.0f, 0.0f);
			vgui_widget_set_grow(l, grow);
		}
		vgui_widget_set_text_align(l, align, 0.5f);
	};
	col(cols[0], 3.0f, 0.0f, header ? kMuted : kText, 0.0f);
	col(cols[1], 2.0f, 0.0f, kMuted, 0.0f);
	col(cols[2], 2.0f, 0.0f, kMuted, third_align);
	col(cols[3], 0.0f, 72.0f, kMuted, 1.0f);
	return row;
}

// 表格行之间的 1px 分隔线（横向拉伸）。
void add_hairline(vgui_widget* parent)
{
	vgui_widget* line = vgui_widget_add(parent, VGUI_PANEL, nullptr);
	vgui_widget_set_size(line, 0.0f, 1.0f);
	vgui_widget_set_background(line, kBorder);
	vgui_widget_set_border(line, kTransparent, 0.0f);
	vgui_widget_set_input_enabled(line, 0);
}

vgui_widget* add_section_card(vgui_widget* parent, const char* title)
{
	vgui_widget* card = vgui_widget_add(parent, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(card, VGUI_LAYOUT_COLUMN);
	vgui_widget_set_align_items(card, VGUI_ALIGN_STRETCH);
	vgui_widget_set_gap(card, 4.0f);
	vgui_widget_set_background(card, kCard);
	vgui_widget_set_rounding(card, kRadiusCard);
	vgui_widget_set_padding(card, 16.0f, 16.0f, 16.0f, 16.0f);
	vgui_widget_set_margin(card, 0.0f, 0.0f, 16.0f, 0.0f);
	add_label(card, title, 16.0f, kText);
	return card;
}

void add_switch_row(vgui_widget* card, const char* label, bool on,
	vgui_value_fn fn = nullptr, void* user = nullptr, bool divider = true)
{
	// 卡片内的行同样用 1px 分隔线，而不是 PANEL 默认的整圈边框。
	if (divider)
		add_hairline(card);
	vgui_widget* row = vgui_widget_add(card, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(row, VGUI_LAYOUT_ROW);
	vgui_widget_set_align_items(row, VGUI_ALIGN_CENTER);
	vgui_widget_set_justify(row, VGUI_JUSTIFY_SPACE_BETWEEN);
	vgui_widget_set_size(row, 0.0f, 44.0f);
	make_flat(row);
	add_label(row, label, 14.0f, kText);
	vgui_widget* sw = vgui_widget_add(row, VGUI_SWITCH, nullptr);
	vgui_widget_set_size(sw, 44.0f, 24.0f);
	vgui_widget_set_value(sw, on ? 1.0f : 0.0f);
	if (fn)
		vgui_widget_on_value(sw, fn, user);
}

// ---- 页面构建 ----
void on_recent_row(vgui_widget* widget, const vgui_event* event, void* user)
{
	(void)widget;
	if (!event || event->type != VGUI_EVENT_CLICK)
		return;
	auto* target = static_cast<HomeRecentTarget*>(user);
	if (!target || !target->shell || target->path.empty())
		return;
	Shell& shell = *target->shell;
	shell.queue.clear();
	shell.queue.add(target->path);
	play_queue_index(shell, 0);
}

void build_home(Shell& shell)
{
	vgui_widget* c = shell.content;
	add_label(c, greeting_now().c_str(), 24.0f, kText);

	if (shell.library.tracks().empty())
	{
		add_label(c, shell.library.folders().empty()
			? "还没有音乐。点击右上角「扫描曲库」，选择你的音乐文件夹即可载入真实曲库。"
			: "正在扫描曲库…", 14.0f, kMuted);
		return;
	}
	add_label(c, "继续上次的聆听，或从曲库中挑一张专辑", 14.0f, kMuted);

	// 最近播放（M4）：有播放历史时显示真实曲目；没有时回退到专辑网格。
	vgui_widget* rp_head = vgui_widget_add(c, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(rp_head, VGUI_LAYOUT_ROW);
	vgui_widget_set_align_items(rp_head, VGUI_ALIGN_CENTER);
	vgui_widget_set_size(rp_head, 0.0f, 32.0f);
	make_flat(rp_head);
	add_label(rp_head, "最近播放", 18.0f, kText);
	vgui_widget* spacer = vgui_widget_add(rp_head, VGUI_PANEL, nullptr);
	vgui_widget_set_grow(spacer, 1.0f);
	make_flat(spacer);

	const auto recent_plays = shell.store.history(5);
	if (recent_plays.empty())
	{
		add_link_button(rp_head, "浏览专辑", on_link_click,
			new LinkTarget{ &shell, Page::Albums });
		const auto albums = shell.library.albums();
		vgui_widget* cards = vgui_widget_add(c, VGUI_PANEL, nullptr);
		vgui_widget_set_layout(cards, VGUI_LAYOUT_ROW);
		vgui_widget_set_align_items(cards, VGUI_ALIGN_START);
		vgui_widget_set_gap(cards, 16.0f);
		const int album_limit = (albums.size() > 4)
			? 4 : static_cast<int>(albums.size());
		for (int i = 0; i < album_limit; ++i)
			make_album_card(cards, shell, albums[i], 140.0f);
	}
	else
	{
		add_link_button(rp_head, "浏览曲库", on_link_click,
			new LinkTarget{ &shell, Page::Songs });
		vgui_widget* table = vgui_widget_add(c, VGUI_PANEL, nullptr);
		vgui_widget_set_layout(table, VGUI_LAYOUT_COLUMN);
		vgui_widget_set_align_items(table, VGUI_ALIGN_STRETCH);
		vgui_widget_set_background(table, kCard);
		vgui_widget_set_rounding(table, kRadiusCard);
		vgui_widget_set_padding(table, 4.0f, 8.0f, 4.0f, 8.0f);
		const char* header[4] = { "标题", "艺术家", "播放次数", "时长" };
		add_table_row(table, header, true, 1.0f);
		add_hairline(table);
		for (std::size_t i = 0; i < recent_plays.size(); ++i)
		{
			const auto& h = recent_plays[i];
			const auto* t = shell.library.find_by_path(h.path);
			const std::string title = t && !t->title.empty()
				? t->title
				: (h.title.empty() ? music::playback::title_from_path(h.path)
					: h.title);
			const std::string artist = t ? t->artist : "";
			const std::string count = std::to_string(h.play_count) + TZ(" 次");
			const std::string dur = format_time(t ? t->duration_ms : 0.0);
			const char* row[4] = { title.c_str(), artist.c_str(),
				count.c_str(), dur.c_str() };
			vgui_widget* line = add_table_row(table, row, false, 1.0f);
			vgui_widget_on_event(line, on_recent_row,
				new HomeRecentTarget{ &shell, h.path });
			if (i + 1 < recent_plays.size())
				add_hairline(table);
		}
		add_label(c, "点击最近播放的一行即可立即播放", 12.0f, kMuted);
	}

	// 最近添加
	vgui_widget* ra_head = vgui_widget_add(c, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(ra_head, VGUI_LAYOUT_ROW);
	vgui_widget_set_align_items(ra_head, VGUI_ALIGN_CENTER);
	vgui_widget_set_size(ra_head, 0.0f, 32.0f);
	make_flat(ra_head);
	add_label(ra_head, "最近添加", 18.0f, kText);
	vgui_widget* spacer2 = vgui_widget_add(ra_head, VGUI_PANEL, nullptr);
	vgui_widget_set_grow(spacer2, 1.0f);
	make_flat(spacer2);
	LinkTarget* songs_target = new LinkTarget{ &shell, Page::Songs };
	add_link_button(ra_head, "查看全部", on_link_click, songs_target);

	const auto recent = shell.library.recently_added(6);
	vgui_widget* table = vgui_widget_add(c, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(table, VGUI_LAYOUT_COLUMN);
	vgui_widget_set_align_items(table, VGUI_ALIGN_STRETCH);
	vgui_widget_set_background(table, kCard);
	vgui_widget_set_rounding(table, kRadiusCard);
	vgui_widget_set_padding(table, 4.0f, 8.0f, 4.0f, 8.0f);
	const char* header[4] = { "标题", "艺术家", "专辑", "时长" };
	add_table_row(table, header, true);
	add_hairline(table);
	for (std::size_t i = 0; i < recent.size(); ++i)
	{
		const music::library::Track& t = *recent[i];
		const std::string dur = format_time(t.duration_ms);
		const char* row[4] = { t.title.c_str(), t.artist.c_str(),
			t.album.c_str(), dur.c_str() };
		add_table_row(table, row, false);
		if (i + 1 < recent.size())
			add_hairline(table);
	}
}

// 从当前歌曲页可见列表（已过滤）重建播放队列，并从 clicked_id 对应的曲目开始播放。
// song_view 只装曲目（分组标题行不入表），所以索引与列表顺序一一对应。
void replace_queue_with_library(Shell& shell, std::uint64_t clicked_id)
{
	std::size_t clicked = shell.song_view.size();
	for (std::size_t i = 0; i < shell.song_view.size(); ++i)
		if (shell.song_view[i] == clicked_id)
		{
			clicked = i;
			break;
		}
	if (clicked >= shell.song_view.size())
		return;

	std::size_t begin = 0;
	std::size_t end = shell.song_view.size();
	if (end > kMaxAutoQueue && shell.song_sort_mode == 0)
	{
		// 大列表只入队「同一张专辑的连续段」：歌曲页默认按专辑排序，所以
		// 上下相邻的同专辑曲目就是整张唱片。这样双击第一首仍是「听整张」
		// 的直觉，又不会把几万首塞进队列。
		const music::library::Track* head = shell.library.find_by_id(clicked_id);
		const std::string album = head ? head->album : std::string();
		begin = clicked;
		end = clicked + 1;
		if (!album.empty())
		{
			while (begin > 0)
			{
				const music::library::Track* prev =
					shell.library.find_by_id(shell.song_view[begin - 1]);
				if (!prev || prev->album != album)
					break;
				--begin;
			}
			while (end < shell.song_view.size())
			{
				const music::library::Track* next =
					shell.library.find_by_id(shell.song_view[end]);
				if (!next || next->album != album)
					break;
				++end;
			}
		}
		// 极端情况：整张专辑（或同名专辑合并过多）仍超上限，只放这一首。
		if (end - begin > kMaxAutoQueue)
		{
			begin = clicked;
			end = clicked + 1;
		}
		show_notice(shell,
			TZ("列表共 ") + std::to_string(shell.song_view.size()) + TZ(" 首，已只加入本专辑 ") +
				std::to_string(end - begin) + TZ(" 首"), 4000);
	}

	else if (end > kMaxAutoQueue)
	{
		// 非专辑排序时同专辑曲目在视图中不连续：从点击处按当前排序顺序入队，上限保护不变。
		begin = clicked;
		end = std::min(shell.song_view.size(), clicked + kMaxAutoQueue);
		show_notice(shell, TZ("列表共 ") + std::to_string(shell.song_view.size()) + TZ(" 首，已按当前顺序加入 ") + std::to_string(end - begin) + TZ(" 首"), 4000);
	}

	std::vector<std::string> paths;
	paths.reserve(end - begin);
	for (std::size_t i = begin; i < end; ++i)
	{
		if (const auto* t = shell.library.find_by_id(shell.song_view[i]))
			paths.push_back(t->path);
	}
	shell.queue.clear();
	for (auto& p : paths)
		shell.queue.add(std::move(p));
	// 在入队范围内定位被点击的曲目，作为播放起点。
	if (!shell.queue.empty())
		play_queue_index(shell, std::min(clicked - begin, shell.queue.size() - 1));
}

// 歌曲页双击：替换队列并播放。列表项 user 存的是 track id。
void on_library_song_activate(vgui_widget* widget, vgui_item_id item, void* user)
{
	auto* shell = static_cast<Shell*>(user);
	const auto raw = reinterpret_cast<std::uintptr_t>(
		vgui_list_get_item_user(widget, item));
	if (SDL_getenv("MUSIC_LIB_PROFILE"))
		std::fprintf(stderr, "[activate] item=%llu id=%llu\n",
			static_cast<unsigned long long>(item),
			static_cast<unsigned long long>(raw));
	if (raw == 0)
		return;
	replace_queue_with_library(*shell, static_cast<std::uint64_t>(raw));
}

// 歌曲页右键：取真实曲目路径，打开与队列行一致的功能菜单。
void on_library_song_context(vgui_widget* widget, const vgui_event* event, void* user)
{
	if (!event || event->type != VGUI_EVENT_MOUSE_DOWN || event->button != 3 || !event->item)
		return;
	auto* shell = static_cast<Shell*>(user);
	const auto raw = reinterpret_cast<std::uintptr_t>(
		vgui_list_get_item_user(widget, event->item));
	if (raw == 0)
		return;
	const auto* t = shell->library.find_by_id(static_cast<std::uint64_t>(raw));
	if (!t)
		return;
	MenuTarget m;
	m.title = t->title;
	m.detail = t->artist + " · " + t->album;
	if (const std::string fmt = format_label(t->format); !fmt.empty())
		m.detail += " · " + fmt;
	m.path = t->path;
	{
		// 多选时按歌曲页当前视图顺序收集全部选区路径。
		const auto users = selected_item_users(widget, event->item);
		for (const std::uint64_t id : shell->song_view)
		{
			if (std::find(users.begin(), users.end(), static_cast<std::uintptr_t>(id)) == users.end())
				continue;
			if (const auto* selected = shell->library.find_by_id(id))
				m.paths.push_back(selected->path);
		}
	}
	open_track_menu(*shell, widget, event->x, event->y, std::move(m));
}

// 歌曲页一行曲目。分组标题行也走 vgui_list_add_item，但 user 留空 ——
// 双击/右键回调都以 user==0 判非法行，标题行因此自动不可操作。
vgui_item_id add_song_row(vgui_widget* list, const music::library::Track& t)
{
	const vgui_item_id item = vgui_list_add_item(
		list, t.title.c_str(), reinterpret_cast<void*>(t.id));
	const std::string detail = track_detail_suffix(t,
		t.artist + " · " + t.album + " · " + format_time(t.duration_ms));
	vgui_list_set_item_detail(list, item, detail.c_str());
	mark_missing_row(list, item, &t);
	return item;
}

// 分组标题行：muted 灰字 + 无副标题，只做视觉分段，不可选中播放。
void add_song_group(vgui_widget* list, const std::string& title, std::size_t count)
{
	const std::string text = title + TZ("（") + std::to_string(count) + TZ(" 首）");
	const vgui_item_id item = vgui_list_add_item(list, text.c_str(), nullptr);
	vgui_list_set_item_detail(list, item, "");
	vgui_list_set_item_text_color(list, item, kMuted);
}

// 搜索结果的排版计划：标题与搜索词完全一致的单独置顶，其余按
// 「专辑 · 艺术家」归组，组内按碟号/音轨号排序。
// 命中太少（<3 首）或只归出 1 组时 grouped=false —— 只有一组标题行只是
// 噪音，平铺反而更紧凑。
struct SongGrouping
{
	std::vector<const music::library::Track*> exact;
	std::vector<std::vector<const music::library::Track*>> groups;
	bool grouped = false;
};

SongGrouping plan_song_groups(
	const std::vector<const music::library::Track*>& hits, const std::string& q)
{
	SongGrouping plan;
	if (hits.size() < 3 || q.empty())
		return plan;

	std::vector<const music::library::Track*> rest;
	for (const music::library::Track* t : hits)
	{
		if (to_lower(t->title) == q)
			plan.exact.push_back(t);
		else
			rest.push_back(t);
	}

	// 组键含艺术家，避免同名专辑（如各家的「精选集」）被并成一组。
	// 组序沿用首次命中的先后 —— rank 已把标题命中排前，最相关的组自然靠前。
	std::unordered_map<std::string, std::size_t> by_key;
	for (const music::library::Track* t : rest)
	{
		const std::string key =
			to_lower(t->album) + '\x1f' + to_lower(t->artist);
		std::size_t g = 0;
		auto it = by_key.find(key);
		if (it == by_key.end())
		{
			g = plan.groups.size();
			by_key.emplace(key, g);
			plan.groups.emplace_back();
		}
		else
			g = it->second;
		plan.groups[g].push_back(t);
	}
	for (auto& group : plan.groups)
	{
		std::stable_sort(group.begin(), group.end(),
			[](const music::library::Track* a, const music::library::Track* b)
			{
				if (a->disc_no != b->disc_no)
					return a->disc_no < b->disc_no;
				if (a->track_no != b->track_no)
					return a->track_no < b->track_no;
				return a->title < b->title;
			});
	}

	plan.grouped = !plan.exact.empty() || plan.groups.size() >= 2;
	return plan;
}

// 按计划铺行。shell.song_view 只装曲目 id，标题行不入表 —— 播放队列与
// 列表顺序因此天然对齐（replace_queue_with_library 依赖这一点）。
void fill_search_hits(vgui_widget* list, Shell& shell,
	const std::vector<const music::library::Track*>& hits,
	const SongGrouping& plan)
{
	auto emit = [&](const music::library::Track* t)
	{
		shell.song_view.push_back(t->id);
		add_song_row(list, *t);
	};

	if (!plan.grouped)
	{
		for (const music::library::Track* t : hits)
			emit(t);
		return;
	}

	// 置顶组：标题完全命中，用户多半就是在找这一首。
	if (!plan.exact.empty())
	{
		add_song_group(list, "精确匹配", plan.exact.size());
		for (const music::library::Track* t : plan.exact)
			emit(t);
	}

	for (const auto& group : plan.groups)
	{
		const music::library::Track* head = group.front();
		std::string title = head->album.empty()
			? std::string("未标记专辑") : TZ("专辑 · ") + head->album;
		if (!head->album.empty() && !head->artist.empty())
			title += " · " + head->artist;
		add_song_group(list, title, group.size());
		for (const music::library::Track* t : group)
			emit(t);
	}
}

// 歌曲页选中回调：分组标题行只是视觉分段，点中后立刻撤销选择，
// 免得整行高亮成一条色带、还能被回车「激活」。
// 这里会重入 notify（selected=0），回调随即判 !selected 返回，只递归一层。
void on_song_select(vgui_widget* list, vgui_item_id item, int selected, void* user)
{
	(void)user;
	if (!selected || vgui_list_get_item_user(list, item) != nullptr)
		return;
	vgui_list_select(list, item, 0);
}

void refresh_search_results(Shell& shell);

void build_songs(Shell& shell)
{
	vgui_widget* c = shell.content;
	add_label(c, "歌曲", 24.0f, kText);

	const bool focus_search = shell.search_focused || shell.focus_search_after_build;
	shell.search_focused = false;
	shell.focus_search_after_build = false;

	const auto& all = shell.library.tracks();
	if (all.empty())
	{
		add_label(c,
			shell.library.folders().empty()
				? "点击右上角「扫描曲库」选择音乐文件夹，即可载入真实歌曲"
				: "正在扫描曲库…",
			13.0f, kMuted);
		return;
	}

	// 筛选只重建下方结果区，保留编辑框、焦点及其输入状态。
	{
		vgui_widget* row = vgui_widget_add(c, VGUI_PANEL, nullptr);
		vgui_widget_set_layout(row, VGUI_LAYOUT_ROW);
		vgui_widget_set_align_items(row, VGUI_ALIGN_CENTER);
		vgui_widget_set_size(row, 0.0f, 44.0f);
		vgui_widget_set_gap(row, 10.0f);
		make_flat(row);
		vgui_widget* search = vgui_widget_add(row, VGUI_EDIT, nullptr);
		vgui_widget_set_grow(search, 1.0f);
		vgui_widget_set_size(search, 0.0f, 34.0f);
		vgui_widget_set_max_size(search, 480.0f, 0.0f);
		vgui_widget_set_rounding(search, 8.0f);
		vgui_widget_set_background(search, pick(0xFF10141C, 0xFFFFFFFF));
		// 浅色主题下白底搜索框需要一条细边，否则和页面底色糊在一起。
		vgui_widget_set_border(search, kBorder, 1.0f);
		vgui_edit_set_placeholder(search, "搜索歌曲、专辑、艺术家…");
		const std::string& restore = !shell.search_pending_raw.empty()
			? shell.search_pending_raw
			: shell.search_raw;
		if (!restore.empty())
			vgui_edit_set_text(search, restore.c_str());
		vgui_widget_on_text(search, on_search_text, &shell);
		vgui_widget_on_event(search, on_search_event, &shell);
		shell.search_edit = search;
		add_outlined_button(row, "清除", on_clear_search_click, &shell);
		add_outlined_button(row, song_sort_button_text(shell.song_sort_mode).c_str(), on_song_sort_click, &shell);

		if (focus_search)
			vgui_set_focus(shell.ui, search);
	}

	refresh_search_results(shell);
}

void refresh_search_results(Shell& shell)
{
	shell.pending_search_refresh = false;
	if (!shell.search_edit)
		return;
	// 提示和列表保留为内容区的直接子控件，窗口过矮时仍由外层处理滚动。
	vgui_widget* c = shell.content;
	vgui_widget_destroy(shell.search_hint);
	vgui_widget_destroy(shell.search_list);
	shell.search_hint = nullptr;
	shell.song_view.clear();

	// 先算出结果并给出提示，再建列表：列表 grow=1 会吃掉剩余高度，
	// 提示标签放在它后面就跑到窗口底部去了。
	const std::string q = shell.search_query;
	std::vector<const music::library::Track*> hits = shell.library.search(q);
	SongGrouping grouping;
	if (!q.empty())
	{
		// 标题命中的排前面，其次艺术家、专辑，这样「最想要的那首」不会
		// 淹没在同名专辑的一堆曲目里。
		auto rank = [&q](const music::library::Track* t)
		{
			if (to_lower(t->title).find(q) != std::string::npos)
				return 0;
			if (to_lower(t->artist).find(q) != std::string::npos)
				return 1;
			return 2;
		};
		std::stable_sort(hits.begin(), hits.end(),
			[&rank](const music::library::Track* a, const music::library::Track* b)
			{
				return rank(a) < rank(b);
			});
		grouping = plan_song_groups(hits, q);
		const std::string hint = TZ("搜索「") + shell.search_raw + TZ("」：共 ") +
			std::to_string(hits.size()) + TZ(" 首") +
			(grouping.grouped ? " · 按专辑分组，精确匹配置顶" : "") +
			" · 回车立即应用，Esc 清除";
		shell.search_hint = add_label(c, hint.c_str(), 12.0f, kMuted);
	}
	else if (shell.song_sort_mode != 0)
	{
		// 无搜索词时按用户选择的排序展示；有搜索词时保持命中优先级排序（见上）。
		sort_song_hits(hits, shell.song_sort_mode);
		const std::string hint = song_sort_button_text(shell.song_sort_mode) +
			TZ(" · 共 ") + std::to_string(hits.size()) + TZ(" 首");
		shell.search_hint = add_label(c, hint.c_str(), 12.0f, kMuted);
	}

	vgui_widget* list = shell.search_list = vgui_widget_add(c, VGUI_LIST, nullptr);
	// 列表默认宽度来自 style.list.req_width(220)，只设 grow 不会横向拉伸。
	// 显式清零宽高需求，才能让父级 COLUMN + ALIGN_STRETCH 把它撑满内容区。
	vgui_widget_set_size(list, 0.0f, 0.0f);
	vgui_widget_set_grow(list, 1.0f);
	vgui_list_set_selection_mode(list, VGUI_SELECTION_MULTIPLE);
	vgui_list_set_empty_text(list, "没有匹配的歌曲");

	fill_search_hits(list, shell, hits, grouping);
	vgui_list_on_select(list, on_song_select, &shell);
	vgui_list_on_activate(list, on_library_song_activate, &shell);
	vgui_widget_on_event(list, on_library_song_context, &shell);
}

// 专辑页「显示更多」：再铺一批卡片。走 content 重建而不是就地追加，
// 免得网格与底部按钮的先后顺序要单独维护。
void on_album_show_more(vgui_widget* widget, const vgui_event* event, void* user)
{
	(void)widget;
	if (event->type != VGUI_EVENT_CLICK)
		return;
	auto* shell = static_cast<Shell*>(user);
	shell->album_limit += kAlbumBatch;
	shell->pending_content_rebuild = true;
}

// 专辑详情「返回」：清掉选中状态回到网格。
void on_album_back(vgui_widget* widget, const vgui_event* event, void* user)
{
	(void)widget;
	if (event->type != VGUI_EVENT_CLICK)
		return;
	auto* shell = static_cast<Shell*>(user);
	shell->album_detail_title.clear();
	shell->album_detail_artist.clear();
	shell->pending_content_rebuild = true;
}

// 专辑网格列数：按当前窗口宽估算内容区内宽。vgui 的 WRAP 面板在 COLUMN 里
// 按「单列」测内在高度（可用宽取不到父级宽度），所以网格改手动分行：行高
// 由卡片自然撑出，内容区纵向滚动才成立（WRAP 时只有首屏两行能看见）。
int album_grid_columns(Shell& shell, float card_w)
{
	if (!shell.ui || card_w <= 0.0f)
		return 1;
	int win_w = 0;
	vgui_context_get_size(shell.ui, &win_w, nullptr);
	float scale = vgui_context_get_ui_scale(shell.ui);
	if (scale <= 0.0f)
		scale = 1.0f;
	// 减侧栏与内容区左右内边距，再留一点滚动条余量，宁可少排一列也不溢出。
	const float inner = win_w / scale - kSideBarW - 2.0f * kContentPad - 16.0f;
	if (inner < card_w)
		return 1;
	const int cols = static_cast<int>((inner + 16.0f) / (card_w + 16.0f));
	return std::max(cols, 1);
}

// 手动分行铺专辑卡：每行一个 ROW 面板（卡片自然高撑行高），行间由内容区
// 的 gap(16) 与网格 gap 一致。count 只铺前 count 张（专辑页分批用）。
void add_album_grid(vgui_widget* parent, Shell& shell,
	const std::vector<music::library::AlbumRef>& albums, std::size_t count,
	float card_w)
{
	const std::size_t total = std::min(count, albums.size());
	if (total == 0)
		return;
	const int cols = album_grid_columns(shell, card_w);
	for (std::size_t begin = 0; begin < total; begin += static_cast<std::size_t>(cols))
	{
		vgui_widget* row = vgui_widget_add(parent, VGUI_PANEL, nullptr);
		vgui_widget_set_layout(row, VGUI_LAYOUT_ROW);
		vgui_widget_set_align_items(row, VGUI_ALIGN_START);
		vgui_widget_set_gap(row, 16.0f);
		make_flat(row);
		const std::size_t end =
			std::min(total, begin + static_cast<std::size_t>(cols));
		for (std::size_t i = begin; i < end; ++i)
			make_album_card(row, shell, albums[i], card_w);
	}
}

// 从全部专辑刷新筛选选项（艺术家按专辑艺术家计，年份只收有年份的）。
// 当前筛选值已不在选项里（如重新扫描后）则自动清空，免得网格空转无解。
void refresh_album_filter_options(Shell& shell,
	const std::vector<music::library::AlbumRef>& albums)
{
	shell.album_artist_options.clear();
	shell.album_year_options.clear();
	for (const auto& a : albums)
	{
		if (!a.artist.empty() &&
			std::find(shell.album_artist_options.begin(),
				shell.album_artist_options.end(), a.artist) == shell.album_artist_options.end())
			shell.album_artist_options.push_back(a.artist);
		if (a.year > 0 &&
			std::find(shell.album_year_options.begin(),
				shell.album_year_options.end(), a.year) == shell.album_year_options.end())
			shell.album_year_options.push_back(a.year);
	}
	std::sort(shell.album_artist_options.begin(), shell.album_artist_options.end());
	std::sort(shell.album_year_options.begin(), shell.album_year_options.end());
	if (!shell.album_filter_artist.empty() &&
		std::find(shell.album_artist_options.begin(),
			shell.album_artist_options.end(), shell.album_filter_artist) == shell.album_artist_options.end())
		shell.album_filter_artist.clear();
	if (shell.album_filter_year > 0 &&
		std::find(shell.album_year_options.begin(),
			shell.album_year_options.end(), shell.album_filter_year) == shell.album_year_options.end())
		shell.album_filter_year = 0;
}

// 筛选循环：「全部」排首位，点一次进第一个选项，点过最后一个回「全部」。
template <typename T>
T next_filter_value(const std::vector<T>& options, const T& current, const T& all)
{
	if (current == all)
		return options.empty() ? all : options.front();
	for (std::size_t i = 0; i < options.size(); ++i)
	{
		if (options[i] != current)
			continue;
		return i + 1 < options.size() ? options[i + 1] : all;
	}
	return all;
}

void on_album_filter_artist_click(vgui_widget* widget, const vgui_event* event, void* user)
{
	(void)widget;
	if (!event || event->type != VGUI_EVENT_CLICK || !user)
		return;
	auto* shell = static_cast<Shell*>(user);
	shell->album_filter_artist = next_filter_value(
		shell->album_artist_options, shell->album_filter_artist, std::string());
	shell->album_limit = kAlbumBatch;
	shell->pending_content_rebuild = true;
}

void on_album_filter_year_click(vgui_widget* widget, const vgui_event* event, void* user)
{
	(void)widget;
	if (!event || event->type != VGUI_EVENT_CLICK || !user)
		return;
	auto* shell = static_cast<Shell*>(user);
	shell->album_filter_year = next_filter_value(
		shell->album_year_options, shell->album_filter_year, 0);
	shell->album_limit = kAlbumBatch;
	shell->pending_content_rebuild = true;
}

void on_album_filter_clear_click(vgui_widget* widget, const vgui_event* event, void* user)
{
	(void)widget;
	if (!event || event->type != VGUI_EVENT_CLICK || !user)
		return;
	auto* shell = static_cast<Shell*>(user);
	shell->album_filter_artist.clear();
	shell->album_filter_year = 0;
	shell->album_limit = kAlbumBatch;
	shell->pending_content_rebuild = true;
}

// 艺术家聚合口径：原始艺术家为空时归到「未知艺术家」（LibraryService::artists），
// 详情页按同一口径匹配曲目，保证列表行与详情严格对齐。
std::string artist_display_name(const music::library::Track& t)
{
	return t.artist.empty() ? std::string("未知艺术家") : t.artist;
}

// 详情页内嵌列表的行高：与 vgui_list_row_height 同口径（样式 row_height=0
// 时取字体行高 + 10）。列表高度按行数定死，不抢外层滚动剩余空间。
float detail_list_row_height(vgui_widget* list)
{
	return vgui_widget_get_line_height(list) + 10.0f;
}

// 详情页段落标题（与首页 rp_head 同款行高/字号）。
void add_section_head(vgui_widget* parent, const char* text)
{
	vgui_widget* head = vgui_widget_add(parent, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(head, VGUI_LAYOUT_ROW);
	vgui_widget_set_align_items(head, VGUI_ALIGN_CENTER);
	vgui_widget_set_size(head, 0.0f, 32.0f);
	make_flat(head);
	add_label(head, text, 18.0f, kText);
}

// 艺术家详情「返回」：清掉选中回到列表。
void on_artist_back(vgui_widget* widget, const vgui_event* event, void* user)
{
	(void)widget;
	if (!event || event->type != VGUI_EVENT_CLICK || !user)
		return;
	auto* shell = static_cast<Shell*>(user);
	shell->artist_detail_name.clear();
	shell->pending_content_rebuild = true;
}

// 艺术家列表双击：行 user 存 artist_view 下标 + 1，进该艺术家详情。
void on_artist_activate(vgui_widget* widget, vgui_item_id item, void* user)
{
	auto* shell = static_cast<Shell*>(user);
	if (!shell)
		return;
	const auto raw = reinterpret_cast<std::uintptr_t>(
		vgui_list_get_item_user(widget, item));
	if (raw == 0 || raw - 1 >= shell->artist_view.size())
		return;
	shell->artist_detail_name = shell->artist_view[raw - 1];
	shell->pending_content_rebuild = true;
}

// 艺术家详情：热门歌曲（按播放次数）、专辑、全部歌曲。热门/全部共用
// song_view（该艺术家全部曲目），双击任一行都从完整列表建队再播放，
// 与歌曲页/专辑详情同一套语义。
void build_artist_detail(Shell& shell)
{
	vgui_widget* c = shell.content;

	vgui_widget* head = vgui_widget_add(c, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(head, VGUI_LAYOUT_ROW);
	vgui_widget_set_align_items(head, VGUI_ALIGN_CENTER);
	vgui_widget_set_size(head, 0.0f, 44.0f);
	vgui_widget_set_gap(head, 12.0f);
	vgui_widget* back = add_outlined_button(head, "← 返回艺术家", on_artist_back, &shell);
	vgui_widget_set_size(back, 130.0f, 32.0f);

	std::vector<const music::library::Track*> tracks;
	double total_ms = 0.0;
	for (const auto& t : shell.library.tracks())
	{
		if (artist_display_name(t) != shell.artist_detail_name)
			continue;
		tracks.push_back(&t);
		total_ms += t.duration_ms;
	}
	if (tracks.empty())
	{
		add_label(c, "这位艺术家已经不在曲库里了", 13.0f, kMuted);
		return;
	}

	const auto all_albums = shell.library.albums();
	std::vector<music::library::AlbumRef> albums;
	for (const auto& a : all_albums)
		if (a.artist == shell.artist_detail_name)
			albums.push_back(a);

	add_label(c, shell.artist_detail_name.c_str(), 24.0f, kText);
	const std::string sub = std::to_string(tracks.size()) + TZ(" 首 · ") +
		std::to_string(albums.size()) + TZ(" 张专辑") + " · " + format_time(total_ms);
	add_label(c, sub.c_str(), 12.0f, kMuted);

	shell.song_view.clear();
	shell.song_view.reserve(tracks.size());
	for (const music::library::Track* t : tracks)
		shell.song_view.push_back(t->id);

	// 热门歌曲：播放次数降序，取前五；一次都没播过则只显示提示，
	// 不摆一排 0 次的误导列表。次数取播放历史（Track.play_count 未与
	// 历史同步、恒为 0，直接用它热门永远是空的）。
	add_section_head(c, "热门歌曲");
	std::vector<std::pair<int, const music::library::Track*>> hot;
	for (const music::library::Track* t : tracks)
	{
		const int count = shell.store.play_count(t->path);
		if (count > 0)
			hot.emplace_back(count, t);
	}
	std::stable_sort(hot.begin(), hot.end(),
		[](const std::pair<int, const music::library::Track*>& a,
			const std::pair<int, const music::library::Track*>& b)
		{
			if (a.first != b.first)
				return a.first > b.first;
			return to_lower(a.second->title) < to_lower(b.second->title);
		});
	if (hot.size() > 5)
		hot.resize(5);
	if (hot.empty())
	{
		add_label(c, "暂无播放记录", 13.0f, kMuted);
	}
	else
	{
		vgui_widget* list = vgui_widget_add(c, VGUI_LIST, nullptr);
		vgui_widget_set_size(list, 0.0f,
			detail_list_row_height(list) * static_cast<float>(hot.size()));
		vgui_list_set_selection_mode(list, VGUI_SELECTION_SINGLE);
		vgui_list_set_empty_text(list, "暂无播放记录");
		for (const auto& h : hot)
			add_song_row(list, *h.second);
		vgui_list_on_activate(list, on_library_song_activate, &shell);
		vgui_widget_on_event(list, on_library_song_context, &shell);
	}

	// 专辑：该艺术家作为专辑艺术家的唱片（与专辑页聚合口径一致）。
	add_section_head(c, "专辑");
	if (albums.empty())
		add_label(c, "暂无专辑", 13.0f, kMuted);
	else
		add_album_grid(c, shell, albums, albums.size(), 120.0f);

	// 全部歌曲：高度封顶 10 行内部滚动，页面其余部分靠外层滚动看，不抢滚轮。
	add_section_head(c, "全部歌曲");
	{
		const std::size_t shown = std::min<std::size_t>(tracks.size(), 10);
		vgui_widget* list = vgui_widget_add(c, VGUI_LIST, nullptr);
		vgui_widget_set_size(list, 0.0f,
			detail_list_row_height(list) * static_cast<float>(shown));
		vgui_list_set_selection_mode(list, VGUI_SELECTION_SINGLE);
		vgui_list_set_empty_text(list, "暂无歌曲");
		for (const music::library::Track* t : tracks)
			add_song_row(list, *t);
		vgui_list_on_activate(list, on_library_song_activate, &shell);
		vgui_widget_on_event(list, on_library_song_context, &shell);
	}
}

// 专辑详情：返回按钮 + 专辑信息 + 该专辑曲目列表。曲目填进 song_view 后
// 双击走的是歌曲页同一个 replace_queue_with_library，所以队列语义一致。
void build_album_detail(Shell& shell)
{
	vgui_widget* c = shell.content;

	vgui_widget* head = vgui_widget_add(c, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(head, VGUI_LAYOUT_ROW);
	vgui_widget_set_align_items(head, VGUI_ALIGN_CENTER);
	vgui_widget_set_size(head, 0.0f, 44.0f);
	vgui_widget_set_gap(head, 12.0f);
	vgui_widget* back = add_outlined_button(head, "← 返回专辑", on_album_back, &shell);
	vgui_widget_set_size(back, 120.0f, 32.0f);

	std::vector<const music::library::Track*> tracks;
	double total_ms = 0.0;
	std::string cover;
	for (const auto& t : shell.library.tracks())
	{
		const std::string ar = t.album_artist.empty() ? t.artist : t.album_artist;
		if (t.album != shell.album_detail_title || ar != shell.album_detail_artist)
			continue;
		tracks.push_back(&t);
		total_ms += t.duration_ms;
		// 封面取专辑内第一首带封面的曲目（与专辑卡同口径）。
		if (cover.empty() && !t.cover.empty())
			cover = t.cover;
	}
	if (tracks.empty())
	{
		add_label(c, shell.album_detail_title.c_str(), 24.0f, kText);
		add_label(c, "这张专辑已经不在曲库里了", 13.0f, kMuted);
		return;
	}

	std::string sub = shell.album_detail_artist;
	if (!sub.empty() && tracks.front()->year > 0)
		sub += " · ";
	if (tracks.front()->year > 0)
		sub += std::to_string(tracks.front()->year);
	if (!sub.empty())
		sub += " · ";
	sub += std::to_string(tracks.size()) + TZ(" 首 · ") + format_time(total_ms);

	// 封面 + 标题/副标题横排（与专辑卡同一套封面渲染）。
	vgui_widget* info = vgui_widget_add(c, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(info, VGUI_LAYOUT_ROW);
	vgui_widget_set_align_items(info, VGUI_ALIGN_CENTER);
	vgui_widget_set_gap(info, 16.0f);
	make_flat(info);
	vgui_widget* art = vgui_widget_add(info, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(art, VGUI_LAYOUT_COLUMN);
	vgui_widget_set_align_items(art, VGUI_ALIGN_CENTER);
	vgui_widget_set_justify(art, VGUI_JUSTIFY_CENTER);
	vgui_widget_set_padding(art, 0.0f, 0.0f, 0.0f, 0.0f);
	vgui_widget_set_gap(art, 0.0f);
	vgui_widget_set_size(art, 140.0f, 140.0f);
	vgui_widget_set_rounding(art, kRadiusCover);
	vgui_widget_set_background(art, album_color(shell.album_detail_title));
	if (vgui_texture* tex = cover_texture(shell, cover))
	{
		vgui_widget* img = vgui_widget_add(art, VGUI_IMAGE, nullptr);
		vgui_widget_set_size(img, 140.0f, 140.0f);
		vgui_widget_set_rounding(img, kRadiusCover);
		vgui_image_set_texture(img, tex);
		vgui_image_set_fit(img, VGUI_IMAGE_FIT_COVER);
		vgui_widget_set_border(img, kTransparent, 0.0f);
		vgui_widget_set_input_enabled(img, 0);
	}
	else
	{
		add_label(art, "♪", 56.0f, kAccent);
	}
	vgui_widget_set_input_enabled(art, 0);
	vgui_widget* texts = vgui_widget_add(info, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(texts, VGUI_LAYOUT_COLUMN);
	vgui_widget_set_align_items(texts, VGUI_ALIGN_START);
	vgui_widget_set_gap(texts, 6.0f);
	make_flat(texts);
	add_label(texts, shell.album_detail_title.c_str(), 24.0f, kText);
	add_label(texts, sub.c_str(), 12.0f, kMuted);

	vgui_widget* list = vgui_widget_add(c, VGUI_LIST, nullptr);
	vgui_widget_set_size(list, 0.0f, 0.0f);
	vgui_widget_set_grow(list, 1.0f);
	vgui_list_set_selection_mode(list, VGUI_SELECTION_SINGLE);
	vgui_list_set_empty_text(list, "这张专辑没有曲目");
	shell.song_view.clear();
	for (const music::library::Track* t : tracks)
	{
		shell.song_view.push_back(t->id);
		add_song_row(list, *t);
	}
	vgui_list_on_activate(list, on_library_song_activate, &shell);
	vgui_widget_on_event(list, on_library_song_context, &shell);
}

void build_albums(Shell& shell)
{
	// 选中某张专辑时显示详情。
	if (!shell.album_detail_title.empty())
	{
		build_album_detail(shell);
		return;
	}

	vgui_widget* c = shell.content;
	add_label(c, "专辑", 24.0f, kText);

	std::vector<music::library::AlbumRef> albums = shell.library.albums();
	if (albums.empty())
	{
		add_label(c, shell.library.folders().empty()
			? "点击「扫描曲库」载入音乐后，这里会显示专辑网格"
			: "正在扫描曲库…", 13.0f, kMuted);
		return;
	}

	// 筛选选项每轮从全部专辑聚合（筛选按钮在选项间循环，见 on_album_filter_*）。
	refresh_album_filter_options(shell, albums);

	// 顶栏搜索同样过滤专辑页 —— 上千张专辑时，搜索是缩小网格规模最直接
	// 的方式（也是「显示更多」之外的另一条路）。
	if (!shell.search_query.empty())
	{
		std::vector<music::library::AlbumRef> filtered;
		for (auto& a : albums)
		{
			if (to_lower(a.title).find(shell.search_query) != std::string::npos ||
				to_lower(a.artist).find(shell.search_query) != std::string::npos)
				filtered.push_back(std::move(a));
		}
		albums = std::move(filtered);
	}

	// 按艺术家/年份筛选（与搜索词叠加；筛选只在本次运行内有效）。
	if (!shell.album_filter_artist.empty())
	{
		std::vector<music::library::AlbumRef> filtered;
		for (auto& a : albums)
			if (a.artist == shell.album_filter_artist)
				filtered.push_back(std::move(a));
		albums = std::move(filtered);
	}
	if (shell.album_filter_year > 0)
	{
		std::vector<music::library::AlbumRef> filtered;
		for (auto& a : albums)
			if (a.year == shell.album_filter_year)
				filtered.push_back(std::move(a));
		albums = std::move(filtered);
	}

	// 筛选行：艺术家/年份循环按钮 + 生效时才出现的重置按钮。
	{
		vgui_widget* row = vgui_widget_add(c, VGUI_PANEL, nullptr);
		vgui_widget_set_layout(row, VGUI_LAYOUT_ROW);
		vgui_widget_set_align_items(row, VGUI_ALIGN_CENTER);
		vgui_widget_set_size(row, 0.0f, 40.0f);
		vgui_widget_set_gap(row, 10.0f);
		make_flat(row);
		const std::string artist_text = TZ("艺术家：") +
			(shell.album_filter_artist.empty() ? TZ("全部") : shell.album_filter_artist);
		vgui_widget* artist_btn = add_outlined_button(row, artist_text.c_str(),
			on_album_filter_artist_click, &shell);
		vgui_widget_set_size(artist_btn, 210.0f, 34.0f);
		const std::string year_text = TZ("年份：") +
			(shell.album_filter_year > 0 ? std::to_string(shell.album_filter_year) : TZ("全部"));
		vgui_widget* year_btn = add_outlined_button(row, year_text.c_str(),
			on_album_filter_year_click, &shell);
		vgui_widget_set_size(year_btn, 140.0f, 34.0f);
		if (!shell.album_filter_artist.empty() || shell.album_filter_year > 0)
		{
			vgui_widget* clear_btn = add_outlined_button(row, "重置筛选",
				on_album_filter_clear_click, &shell);
			vgui_widget_set_size(clear_btn, 110.0f, 34.0f);
		}
	}

	if (albums.empty())
	{
		if (!shell.search_query.empty())
		{
			add_label(c, (TZ("没有匹配「") + shell.search_raw + TZ("」的专辑")).c_str(),
				13.0f, kMuted);
		}
		else
		{
			add_label(c, "没有符合筛选条件的专辑", 13.0f, kMuted);
		}
		return;
	}

	const std::size_t shown = std::min(albums.size(), shell.album_limit);
	std::string head = TZ("共 ") + std::to_string(albums.size()) + TZ(" 张专辑");
	if (!shell.search_query.empty())
		head += TZ("（搜索「") + shell.search_raw + TZ("」）");
	if (shown < albums.size())
		head += TZ("，已显示前 ") + std::to_string(shown) + TZ(" 张");
	else
		head += "，点击查看曲目";

	// 提示行与「显示更多」放同一个 ROW。
	vgui_widget* bar = vgui_widget_add(c, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(bar, VGUI_LAYOUT_ROW);
	vgui_widget_set_align_items(bar, VGUI_ALIGN_CENTER);
	vgui_widget_set_size(bar, 0.0f, 44.0f);
	vgui_widget_set_gap(bar, 12.0f);
	vgui_widget_set_background(bar, kTransparent);
	vgui_widget* hint = add_label(bar, head.c_str(), 12.0f, kMuted);
	vgui_widget_set_grow(hint, 1.0f);
	if (shown < albums.size())
	{
		const std::string more = TZ("显示更多（还有 ") +
			std::to_string(albums.size() - shown) + TZ(" 张）");
		vgui_widget* button = add_outlined_button(bar, more.c_str(),
			on_album_show_more, &shell);
		vgui_widget_set_size(button, 210.0f, 30.0f);
	}

	// 手动分行而非 WRAP：WRAP 在 COLUMN 里的内在高度按单列算，网格既不
	// 滚动也会溢出盖住后面的行（见 add_album_grid 注释）。
	add_album_grid(c, shell, albums, shown, 140.0f);
}

void build_artists(Shell& shell)
{
	// 选中某位艺术家时显示详情。
	if (!shell.artist_detail_name.empty())
	{
		build_artist_detail(shell);
		return;
	}

	vgui_widget* c = shell.content;
	add_label(c, "艺术家", 24.0f, kText);

	std::vector<music::library::ArtistRef> artists = shell.library.artists();
	if (artists.empty())
	{
		add_label(c, shell.library.folders().empty()
			? "点击「扫描曲库」载入音乐后，这里会显示艺术家列表"
			: "正在扫描曲库…", 13.0f, kMuted);
		return;
	}

	// 顶栏搜索同样过滤艺术家列表（详情在 apply_search 里退出）。
	if (!shell.search_query.empty())
	{
		std::vector<music::library::ArtistRef> filtered;
		for (auto& a : artists)
		{
			if (to_lower(a.name).find(shell.search_query) != std::string::npos)
				filtered.push_back(std::move(a));
		}
		artists = std::move(filtered);
		if (artists.empty())
		{
			add_label(c, (TZ("没有匹配「") + shell.search_raw + TZ("」的艺术家")).c_str(),
				13.0f, kMuted);
			return;
		}
	}

	const std::string hint = TZ("共 ") + std::to_string(artists.size()) +
		TZ(" 位艺术家，双击查看详情");
	add_label(c, hint.c_str(), 12.0f, kMuted);

	vgui_widget* list = vgui_widget_add(c, VGUI_LIST, nullptr);
	// 显式清零宽高需求，才能让父级 COLUMN + ALIGN_STRETCH 把它撑满内容区
	// （与歌曲页列表同一处理；只设 grow 时宽度停留在默认 220）。
	vgui_widget_set_size(list, 0.0f, 0.0f);
	vgui_widget_set_grow(list, 1.0f);
	vgui_list_set_selection_mode(list, VGUI_SELECTION_SINGLE);
	vgui_list_set_empty_text(list, "暂无艺术家");
	shell.artist_view.clear();
	shell.artist_view.reserve(artists.size());
	for (const auto& a : artists)
	{
		shell.artist_view.push_back(a.name);
		// 行 user 存下标 + 1：0 留给「非法行」语义，名字本身不进回调载荷。
		const vgui_item_id item = vgui_list_add_item(list,
			L10N(list, a.name.c_str()),
			reinterpret_cast<void*>(shell.artist_view.size()));
		const std::string detail = std::to_string(a.track_count) +
			TZ(" 首 · ") + format_time(a.duration_ms);
		vgui_list_set_item_detail(list, item, detail.c_str());
	}
	vgui_list_on_activate(list, on_artist_activate, &shell);
}

// ---- M4 歌单页 ----
// 对话框用 Shell 上的 action 标记区分用途，user 直接传 &shell，避免为每次
// 弹窗 new 一个上下文对象（vgui 不负责释放回调 user）。
// 1=新建 2=重命名 3=删除确认 4=把当前队列另存为歌单
void on_playlist_dialog(vgui_context*, int result, const char* text, void* user)
{
	auto* shell = static_cast<Shell*>(user);
	if (!shell)
		return;
	const int action = std::exchange(shell->playlist_dialog_action, 0);
	if (result != VGUI_MODAL_RESULT_CONFIRM)
		return;

	const std::string name = text ? text : "";
	switch (action)
	{
	case 1:
	{
		const auto id = shell->store.create_playlist(name);
		shell->selected_playlist_id = id;
		show_notice(*shell, "已新建歌单", 2000);
		break;
	}
	case 2:
		if (const auto* pl = shell->store.find_playlist(shell->selected_playlist_id);
			pl && pl->favorite)
		{
			show_notice(*shell, "「我喜欢的音乐」不能重命名", 2500);
			return;
		}
		if (!shell->store.rename_playlist(shell->selected_playlist_id, name))
		{
			show_notice(*shell, "重命名失败：名称为空或歌单不存在", 2500);
			return;
		}
		show_notice(*shell, "已重命名歌单", 2000);
		break;
	case 3:
	{
		const auto* doomed = shell->store.find_playlist(shell->selected_playlist_id);
		if (doomed)
		{
			const music::playback::Playlist snap = *doomed;
			if (!shell->store.delete_playlist(shell->selected_playlist_id))
			{
				show_notice(*shell, "内置收藏歌单不能删除", 2500);
				return;
			}
			remember_playlist_deleted(*shell, snap);
			show_notice(*shell, TZ("已删除歌单：") + snap.name, 2600);
		}
		else if (!shell->store.delete_playlist(shell->selected_playlist_id))
		{
			show_notice(*shell, "内置收藏歌单不能删除", 2500);
			return;
		}
		shell->selected_playlist_id = shell->store.playlists().empty()
			? 0 : shell->store.playlists().front().id;
		break;
	}
	case 4:
	{
		std::vector<std::string> paths;
		for (const auto& t : shell->queue.tracks())
			paths.push_back(t.path);
		if (paths.empty())
		{
			show_notice(*shell, "队列为空，没有可保存的曲目", 2500);
			return;
		}
		const auto id = shell->store.create_playlist(name);
		shell->store.add_tracks(id, paths);
		shell->selected_playlist_id = id;
		show_notice(*shell, "已把队列保存为歌单", 2500);
		break;
	}
	default:
		return;
	}
	persist_now(*shell);
	// 歌单结构变化会影响侧边栏的「我的歌单」列表，只重建内容区不够；
	// 整树重建推迟到下一帧（此刻仍在对话框收尾回调里）。
	shell->current_page = Page::Playlists;
	shell->pending_ui_rebuild = true;
}

void prompt_new_playlist(Shell& shell)
{
	if (!shell.ui)
		return;
	shell.playlist_dialog_action = 1;
	vgui_dialog_prompt(shell.ui, "新建歌单", "输入歌单名称：", "新建歌单",
		on_playlist_dialog, &shell);
}

void prompt_rename_playlist(Shell& shell)
{
	if (!shell.ui || shell.selected_playlist_id == 0)
		return;
	const auto* pl = shell.store.find_playlist(shell.selected_playlist_id);
	if (!pl || pl->favorite)
	{
		show_notice(shell, "「我喜欢的音乐」不能重命名", 2500);
		return;
	}
	shell.playlist_dialog_action = 2;
	vgui_dialog_prompt(shell.ui, "重命名歌单", "输入新的名称：",
		pl->name.c_str(), on_playlist_dialog, &shell);
}

void confirm_delete_playlist(Shell& shell)
{
	if (!shell.ui || shell.selected_playlist_id == 0)
		return;
	const auto* pl = shell.store.find_playlist(shell.selected_playlist_id);
	if (!pl || pl->favorite)
	{
		show_notice(shell, "「我喜欢的音乐」不能删除", 2500);
		return;
	}
	shell.playlist_dialog_action = 3;
	const std::string msg = TZ("确定删除歌单「") + pl->name +
		"」？曲目文件不会被删除，删除后可按 Ctrl+Z 撤销。";
	vgui_dialog_confirm(shell.ui, "删除歌单", msg.c_str(), 1,
		on_playlist_dialog, &shell);
}

void prompt_save_queue(Shell& shell)
{
	if (!shell.ui)
		return;
	shell.playlist_dialog_action = 4;
	vgui_dialog_prompt(shell.ui, "保存队列为歌单", "输入歌单名称：",
		"我的队列", on_playlist_dialog, &shell);
}

// 文件名里不能出现的字符换成 '-'，只用于给保存对话框一个默认名。
std::string safe_file_stem(const std::string& name)
{
	std::string out = name;
	for (char& c : out)
		if (c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' ||
			c == '"' || c == '<' || c == '>' || c == '|')
			c = '-';
	if (out.empty())
		out = "playlist";
	return out;
}

// ---- M3U / M3U8 导入导出（作用于当前选中的歌单）----
void import_m3u(Shell& shell)
{
	if (!shell.ui)
		return;
	const std::uint64_t id = shell.selected_playlist_id;
	if (id == 0 || !shell.store.find_playlist(id))
	{
		show_notice(shell, "先选择一个歌单再导入", 2500);
		return;
	}
	if (const auto* pl = shell.store.find_playlist(id); pl && pl->smart)
	{
		show_notice(shell, "智能歌单按规则生成，不能导入曲目", 2500);
		return;
	}

	vgui::file_dialog_options options;
	options.title = "导入 M3U / M3U8 播放列表";
	options.accept_label = "导入";
	options.cancel_label = "取消";
	options.filters = {
		{ "播放列表", "*.m3u;*.m3u8" },
		{ "所有文件", "*" },
	};
	Shell* target = &shell;
	const bool shown = vgui::open_file(options,
		[target, id](const vgui::file_dialog_result& result)
		{
			if (result.failed())
			{
				show_notice(*target, TZ("导入失败：") + result.error, 4000);
				return;
			}
			if (!result.ok())
				return;
			const music::playback::M3uResult parsed = music::playback::read_m3u8(
				music::library::path_from_utf8(result.path()));
			if (!parsed.error.empty())
			{
				show_notice(*target, TZ("导入失败：") + parsed.error, 4000);
				return;
			}
			const auto* pl = target->store.find_playlist(id);
			if (!pl)
				return;   // 对话框打开期间目标歌单被删掉了
			const std::string name = pl->name;
			const int added = target->store.add_tracks(id, parsed.paths);
			persist_now(*target);

			std::string text = TZ("已导入 ") + std::to_string(added) +
				TZ(" 首到「") + name + TZ("」");
			if (parsed.missing > 0)
				text += TZ("，跳过 ") + std::to_string(parsed.missing) + TZ(" 个缺失文件");
			if (parsed.duplicates > 0)
				text += TZ("，合并 ") + std::to_string(parsed.duplicates) + TZ(" 个重复");
			show_notice(*target, text, 4500);
			// 歌单曲目数与侧边栏计数都要刷新，交给下一帧整树重建。
			target->pending_ui_rebuild = true;
		});
	if (!shown)
		show_notice(shell, "系统文件对话框不可用", 4000);
}

void export_m3u(Shell& shell)
{
	if (!shell.ui)
		return;
	const auto* pl = shell.store.find_playlist(shell.selected_playlist_id);
	if (!pl)
	{
		show_notice(shell, "先选择一个歌单再导出", 2500);
		return;
	}
	// 智能歌单导出的是当前按规则生成的静态快照。
	const std::vector<std::string> display_paths = playlist_display_paths(shell, *pl);
	if (display_paths.empty())
	{
		show_notice(shell, "这个歌单还没有歌曲", 2500);
		return;
	}

	vgui::file_dialog_options options;
	options.title = "导出 M3U8 播放列表";
	options.accept_label = "导出";
	options.cancel_label = "取消";
	options.default_name = safe_file_stem(pl->name) + ".m3u8";
	// 默认落在曲库目录里：列表与曲目同树才能写相对路径，整个音乐文件夹
	// 搬走或拷到另一台机器仍然打得开。
	if (!shell.library.folders().empty())
		options.default_location = shell.library.folders().front();
	options.filters = {
		{ "M3U8 播放列表", "*.m3u8" },
		{ "所有文件", "*" },
	};

	// EXTINF 带上「艺术家 - 标题」和时长，导出给别的播放器看更像样。
	std::vector<music::playback::M3uEntry> entries;
	entries.reserve(display_paths.size());
	for (const std::string& path : display_paths)
	{
		music::playback::M3uEntry entry;
		entry.path = path;
		if (const auto* t = shell.library.find_by_path(path))
		{
			entry.title = t->artist.empty() ? t->title
				: t->artist + " - " + t->title;
			entry.duration_ms = t->duration_ms;
		}
		entries.push_back(std::move(entry));
	}
	Shell* target = &shell;
	const bool shown = vgui::save_file(options,
		[target, entries](const vgui::file_dialog_result& result)
		{
			if (result.failed())
			{
				show_notice(*target, TZ("导出失败：") + result.error, 4000);
				return;
			}
			if (!result.ok())
				return;
			// 相对路径优先：与列表同树的曲目写相对，其余退回绝对。
			std::string error;
			music::playback::M3uWriteStats stats;
			const bool ok = music::playback::write_m3u8(
				music::library::path_from_utf8(result.path()), entries, &error,
				true, &stats);
			if (!ok)
			{
				show_notice(*target, TZ("导出失败：") +
					(error.empty() ? std::string("未知错误") : error), 4000);
				return;
			}
			std::string text = TZ("已导出 ") + std::to_string(stats.written) + TZ(" 首");
			if (stats.absolute <= 0)
				text += "（相对路径，可整包搬移）";
			else if (stats.relative <= 0)
				text += "（绝对路径，换机器需重新定位）";
			else
				text += TZ("（相对 ") + std::to_string(stats.relative) + TZ(" 首 · 绝对 ") +
					std::to_string(stats.absolute) + TZ(" 首）");
			show_notice(*target, text, 3500);
		});
	if (!shown)
		show_notice(shell, "系统文件对话框不可用", 4000);
}

void on_clear_queue_click(vgui_widget* widget, const vgui_event* event, void* user)
{
	(void)widget;
	if (!event || event->type != VGUI_EVENT_CLICK)
		return;
	auto* shell = static_cast<Shell*>(user);
	shell->queue.clear();
	if (shell->audio)
		shell->audio->stop();
	persist_now(*shell);
	show_notice(*shell, "已清空播放队列", 2000);
}

void on_save_queue_click(vgui_widget* widget, const vgui_event* event, void* user)
{
	(void)widget;
	if (!event || event->type != VGUI_EVENT_CLICK)
		return;
	prompt_save_queue(*static_cast<Shell*>(user));
}

// 清空当前选中歌单的全部曲目（歌单本身保留）。与清空队列一致：不弹确认，
// 靠 Ctrl+Z 整批恢复（快照带回清空前的完整顺序）。播放不受影响——队列
// 与歌单是两份数据，正在播的歌不会被打断。
void on_clear_playlist_click(vgui_widget* widget, const vgui_event* event, void* user)
{
	(void)widget;
	if (!event || event->type != VGUI_EVENT_CLICK)
		return;
	auto* shell = static_cast<Shell*>(user);
	const auto* pl = shell->store.find_playlist(shell->selected_playlist_id);
	if (!pl)
		return;
	if (pl->paths.empty())
	{
		show_notice(*shell, "这个歌单已经是空的", 1800);
		return;
	}
	const std::string name = pl->name;
	const std::size_t count = pl->paths.size();
	remember_playlist_cleared(*shell, *pl);
	shell->store.clear_tracks(shell->selected_playlist_id);
	persist_now(*shell);
	fill_playlist_tracks(*shell);
	show_notice(*shell, TZ("已清空「") + name + TZ("」（") + std::to_string(count) +
		" 首），按 Ctrl+Z 可恢复", 3200);
}

// 只重填右侧曲目列表，不重建整页（选中歌单、增删歌曲后调用）。
std::vector<std::string> smart_playlist_paths(Shell& shell, const music::playback::Playlist& pl)
{
	std::vector<std::string> paths;
	const std::string needle = to_lower(pl.smart_text);
	const std::time_t now = std::time(nullptr);
	for (const auto& t : shell.library.tracks())
	{
		if (t.missing)
			continue;
		bool match = false;
		switch (pl.smart_kind)
		{
		case 0:
			match = needle.empty() || to_lower(t.genre).find(needle) != std::string::npos;
			break;
		case 1:
			match = needle.empty() ||
				to_lower(t.artist).find(needle) != std::string::npos ||
				to_lower(t.album_artist).find(needle) != std::string::npos;
			break;
		case 2:
			match = t.play_count >= pl.smart_number;
			break;
		case 3:
			match = t.year > 0 && t.year >= pl.smart_number;
			break;
		case 4:
			match = t.added_at > 0 &&
				now - static_cast<std::time_t>(t.added_at) <=
					static_cast<std::time_t>(pl.smart_number) * 86400;
			break;
		default:
			break;
		}
		if (match)
			paths.push_back(t.path);
	}
	return paths;
}

// 详情/播放/导出统一走这里：智能歌单实时生成，普通歌单用存下的路径。
std::vector<std::string> playlist_display_paths(Shell& shell, const music::playback::Playlist& pl)
{
	return pl.smart ? smart_playlist_paths(shell, pl) : pl.paths;
}

void fill_playlist_tracks(Shell& shell)
{
	if (!shell.playlist_tracks)
		return;
	vgui_list_clear(shell.playlist_tracks);
	shell.playlist_track_view.clear();
	const auto* pl = shell.store.find_playlist(shell.selected_playlist_id);
	const std::vector<std::string> display_paths =
		pl ? playlist_display_paths(shell, *pl) : std::vector<std::string>{};
	const std::string heading = pl
		? pl->name + " · " + std::to_string(display_paths.size()) + TZ(" 首") +
			(pl->smart ? TZ("（智能）") : std::string())
		: "歌单详情";
	if (shell.playlist_name)
		vgui_widget_set_text(shell.playlist_name, heading.c_str());
	if (!pl)
		return;
	for (std::size_t i = 0; i < display_paths.size(); ++i)
	{
		const std::string& path = display_paths[i];
		const std::string title = display_title(shell, path);
		const std::string detail = display_detail(shell, path);
		const vgui_item_id item = vgui_list_add_item(shell.playlist_tracks,
			title.c_str(),
			reinterpret_cast<void*>(static_cast<std::uintptr_t>(i + 1)));
		vgui_list_set_item_detail(shell.playlist_tracks, item, detail.c_str());
		mark_missing_row(shell.playlist_tracks, item,
			shell.library.find_by_path(path));
		shell.playlist_track_view.push_back(path);
	}
}

void play_playlist(Shell& shell, std::size_t index)
{
	const auto* pl = shell.store.find_playlist(shell.selected_playlist_id);
	const std::vector<std::string> display_paths =
		pl ? playlist_display_paths(shell, *pl) : std::vector<std::string>{};
	if (!pl || display_paths.empty())
	{
		show_notice(shell, "这个歌单还没有歌曲", 2000);
		return;
	}
	shell.queue.clear();
	for (const auto& path : display_paths)
		shell.queue.add(path);
	play_queue_index(shell, std::min(index, shell.queue.size() - 1));
	show_notice(shell, TZ("播放歌单「") + pl->name + TZ("」"), 2200);
}

void on_playlist_activate(vgui_widget* widget, vgui_item_id item, void* user)
{
	auto* shell = static_cast<Shell*>(user);
	const auto id = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(
		vgui_list_get_item_user(widget, item)));
	if (id == 0)
		return;
	shell->selected_playlist_id = id;
	fill_playlist_tracks(*shell);
}

// 单选即切换右侧详情：vgui 的 activate 只认双击/回车，而左侧列表点一下
// 就该换歌单。内容区重建推迟到下一帧，避免在列表自己的事件回调里销毁它。
void on_playlist_select(vgui_widget* widget, vgui_item_id item, int selected,
	void* user)
{
	if (!selected)
		return;
	auto* shell = static_cast<Shell*>(user);
	const auto id = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(
		vgui_list_get_item_user(widget, item)));
	if (id == 0 || id == shell->selected_playlist_id)
		return;
	shell->selected_playlist_id = id;
	shell->pending_content_rebuild = true;
}

void on_playlist_track_activate(vgui_widget* widget, vgui_item_id item, void* user)
{
	auto* shell = static_cast<Shell*>(user);
	const auto raw = reinterpret_cast<std::uintptr_t>(
		vgui_list_get_item_user(widget, item));
	if (raw == 0)
		return;
	play_playlist(*shell, raw - 1);
}

void on_playlist_track_context(vgui_widget* widget, const vgui_event* event, void* user)
{
	if (!event || event->type != VGUI_EVENT_MOUSE_DOWN || event->button != 3 || !event->item)
		return;
	auto* shell = static_cast<Shell*>(user);
	const auto raw = reinterpret_cast<std::uintptr_t>(
		vgui_list_get_item_user(widget, event->item));
	if (raw == 0 || raw > shell->playlist_track_view.size())
		return;
	const std::string& path = shell->playlist_track_view[raw - 1];
	MenuTarget t;
	t.playlist_index = raw - 1;
	t.path = path;
	t.title = display_title(*shell, path);
	t.detail = display_detail(*shell, path);
	for (const std::uintptr_t u : selected_item_users(widget, event->item))
	{
		const std::size_t index = static_cast<std::size_t>(u - 1);
		if (index < shell->playlist_track_view.size())
			t.playlist_indices.push_back(index);
	}
	std::sort(t.playlist_indices.begin(), t.playlist_indices.end());
	t.playlist_indices.erase(std::unique(t.playlist_indices.begin(), t.playlist_indices.end()), t.playlist_indices.end());
	for (const std::size_t index : t.playlist_indices)
		t.paths.push_back(shell->playlist_track_view[index]);
	open_track_menu(*shell, widget, event->x, event->y, std::move(t));
}

void on_playlist_tool(vgui_widget* widget, const vgui_event* event, void* user)
{
	(void)widget;
	if (!event || event->type != VGUI_EVENT_CLICK)
		return;
	// 按钮的 user 同时要传 Shell，因此用「动作编号 → Shell*」的小结构。
	auto* target = static_cast<PlaylistToolTarget*>(user);
	if (!target || !target->shell)
		return;
	Shell& shell = *target->shell;
	switch (target->action)
	{
	case 1: prompt_new_playlist(shell); break;
	case 2: prompt_rename_playlist(shell); break;
	case 3: confirm_delete_playlist(shell); break;
	case 4: play_playlist(shell, 0); break;
	case 5: import_m3u(shell); break;
	case 6: export_m3u(shell); break;
	case 7: open_smart_dialog(shell); break;
	default: break;
	}
}

void build_playlists(Shell& shell)
{
	vgui_widget* c = shell.content;
	add_label(c, "歌单", 24.0f, kText);
	add_label(c, "新建 / 重命名 / 删除歌单；右键曲目可加入歌单或收藏", 13.0f, kMuted);

	vgui_widget* tools = vgui_widget_add(c, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(tools, VGUI_LAYOUT_ROW);
	vgui_widget_set_align_items(tools, VGUI_ALIGN_CENTER);
	vgui_widget_set_size(tools, 0.0f, 44.0f);
	vgui_widget_set_gap(tools, 8.0f);
	make_flat(tools);
	add_outlined_button(tools, "新建歌单", on_playlist_tool,
		new PlaylistToolTarget{ &shell, 1 });
	add_outlined_button(tools, "新建智能歌单", on_playlist_tool,
		new PlaylistToolTarget{ &shell, 7 });
	add_outlined_button(tools, "重命名", on_playlist_tool,
		new PlaylistToolTarget{ &shell, 2 });
	add_outlined_button(tools, "删除", on_playlist_tool,
		new PlaylistToolTarget{ &shell, 3 });
	add_outlined_button(tools, "导入 M3U8", on_playlist_tool,
		new PlaylistToolTarget{ &shell, 5 });
	add_outlined_button(tools, "导出 M3U8", on_playlist_tool,
		new PlaylistToolTarget{ &shell, 6 });
	add_primary_button(tools, "播放歌单", on_playlist_tool,
		new PlaylistToolTarget{ &shell, 4 });

	vgui_widget* body = vgui_widget_add(c, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(body, VGUI_LAYOUT_ROW);
	vgui_widget_set_align_items(body, VGUI_ALIGN_STRETCH);
	vgui_widget_set_grow(body, 1.0f);
	vgui_widget_set_gap(body, 12.0f);
	make_flat(body);

	vgui_widget* left = vgui_widget_add(body, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(left, VGUI_LAYOUT_COLUMN);
	vgui_widget_set_align_items(left, VGUI_ALIGN_STRETCH);
	vgui_widget_set_size(left, 260.0f, 0.0f);
	vgui_widget_set_gap(left, 6.0f);
	vgui_widget_set_padding(left, 12.0f, 12.0f, 12.0f, 12.0f);
	vgui_widget_set_background(left, kCard);
	vgui_widget_set_rounding(left, kRadiusCard);
	add_label(left, "我的歌单", 15.0f, kText);
	shell.playlist_list = vgui_widget_add(left, VGUI_LIST, nullptr);
	vgui_widget_set_size(shell.playlist_list, 0.0f, 0.0f);
	vgui_widget_set_grow(shell.playlist_list, 1.0f);
	vgui_list_set_selection_mode(shell.playlist_list, VGUI_SELECTION_SINGLE);
	vgui_list_set_empty_text(shell.playlist_list, "还没有歌单");

	if (!shell.store.find_playlist(shell.selected_playlist_id) &&
		!shell.store.playlists().empty())
		shell.selected_playlist_id = shell.store.playlists().front().id;

	shell.playlist_view.clear();
	for (const auto& pl : shell.store.playlists())
	{
		const std::string label = pl.name + "  (" +
			std::to_string(pl.paths.size()) + ")";
		const vgui_item_id item = vgui_list_add_item(shell.playlist_list,
			label.c_str(), reinterpret_cast<void*>(
				static_cast<std::uintptr_t>(pl.id)));
		if (pl.id == shell.selected_playlist_id)
			vgui_list_select(shell.playlist_list, item, 1);
		shell.playlist_view.push_back(pl.id);
	}
	vgui_list_on_select(shell.playlist_list, on_playlist_select, &shell);
	vgui_list_on_activate(shell.playlist_list, on_playlist_activate, &shell);

	vgui_widget* right = vgui_widget_add(body, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(right, VGUI_LAYOUT_COLUMN);
	vgui_widget_set_align_items(right, VGUI_ALIGN_STRETCH);
	vgui_widget_set_grow(right, 1.0f);
	vgui_widget_set_gap(right, 8.0f);
	vgui_widget_set_padding(right, 12.0f, 12.0f, 12.0f, 12.0f);
	vgui_widget_set_background(right, kCard);
	vgui_widget_set_rounding(right, kRadiusCard);
	// 详情头部：歌单名 + 清空按钮。清空作用于当前选中歌单。
	vgui_widget* detail_head = vgui_widget_add(right, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(detail_head, VGUI_LAYOUT_ROW);
	vgui_widget_set_align_items(detail_head, VGUI_ALIGN_CENTER);
	vgui_widget_set_size(detail_head, 0.0f, 44.0f);
	vgui_widget_set_gap(detail_head, 8.0f);
	make_flat(detail_head);
	shell.playlist_name = add_label(detail_head, "歌单详情", 18.0f, kText);
	vgui_widget_set_grow(shell.playlist_name, 1.0f);
	add_outlined_button(detail_head, "清空歌单", on_clear_playlist_click, &shell);
	shell.playlist_tracks = vgui_widget_add(right, VGUI_LIST, nullptr);
	vgui_widget_set_size(shell.playlist_tracks, 0.0f, 0.0f);
	vgui_widget_set_grow(shell.playlist_tracks, 1.0f);
	vgui_list_set_selection_mode(shell.playlist_tracks, VGUI_SELECTION_MULTIPLE);
	vgui_list_set_empty_text(shell.playlist_tracks, "歌单里还没有歌曲");
	vgui_list_on_activate(shell.playlist_tracks, on_playlist_track_activate, &shell);
	vgui_widget_on_event(shell.playlist_tracks, on_playlist_track_context, &shell);
	vgui_list_set_row_drag(shell.playlist_tracks, playlist_row_drag, &shell);
	vgui_drop_target playlist_target = {};
	playlist_target.can_accept = playlist_can_accept;
	playlist_target.hover = playlist_hover;
	playlist_target.drop = playlist_drop;
	playlist_target.user = &shell;
	vgui_widget_set_drop_target(shell.playlist_tracks, &playlist_target);
	add_label(right, "双击播放整张歌单；右键可移除 / 加入其他歌单；拖动行可调整顺序；「清空歌单」与移除都可用 Ctrl+Z 撤销", 12.0f, kMuted);
	fill_playlist_tracks(shell);
}

void build_queue(Shell& shell)
{
	vgui_widget* c = shell.content;

	vgui_widget* empty_card = vgui_widget_add(c, VGUI_PANEL, nullptr);
	shell.empty_card = empty_card;
	vgui_widget_set_layout(empty_card, VGUI_LAYOUT_COLUMN);
	vgui_widget_set_align_items(empty_card, VGUI_ALIGN_CENTER);
	vgui_widget_set_justify(empty_card, VGUI_JUSTIFY_CENTER);
	vgui_widget_set_grow(empty_card, 1.0f);
	vgui_widget_set_gap(empty_card, 8.0f);
	vgui_widget_set_background(empty_card, kCard);
	vgui_widget_set_rounding(empty_card, kRadiusCard);
	add_label(empty_card, "队列为空", 20.0f, kText);
	add_label(empty_card, "打开本地音频文件即可加入播放队列", 13.0f, kMuted);

	vgui_widget* queue_panel = vgui_widget_add(c, VGUI_PANEL, nullptr);
	shell.queue_panel = queue_panel;
	vgui_widget_set_layout(queue_panel, VGUI_LAYOUT_COLUMN);
	vgui_widget_set_align_items(queue_panel, VGUI_ALIGN_STRETCH);
	vgui_widget_set_grow(queue_panel, 1.0f);
	vgui_widget_set_gap(queue_panel, 8.0f);

	vgui_widget* queue_header = vgui_widget_add(queue_panel, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(queue_header, VGUI_LAYOUT_ROW);
	vgui_widget_set_align_items(queue_header, VGUI_ALIGN_CENTER);
	vgui_widget_set_size(queue_header, 0.0f, 44.0f);
	vgui_widget_set_gap(queue_header, 10.0f);
	add_label(queue_header, "当前播放队列", 16.0f, kText);
	shell.queue_count = add_label(queue_header, "0 首", 12.0f, kMuted);
	vgui_widget* qspacer = vgui_widget_add(queue_header, VGUI_PANEL, nullptr);
	vgui_widget_set_grow(qspacer, 1.0f);
	make_flat(qspacer);
	add_outlined_button(queue_header, "保存为歌单", on_save_queue_click, &shell);
	add_outlined_button(queue_header, "清空队列", on_clear_queue_click, &shell);

	vgui_widget* next_row = vgui_widget_add(queue_panel, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(next_row, VGUI_LAYOUT_ROW);
	vgui_widget_set_align_items(next_row, VGUI_ALIGN_CENTER);
	vgui_widget_set_size(next_row, 0.0f, 22.0f);
	make_flat(next_row);
	shell.next_up = add_label(next_row, "下一首：队列已播完", 12.0f, kMuted);
	add_label(queue_panel,
		"右键曲目可移除 / 加入歌单；拖动行可调整顺序；Ctrl+Z 撤销移除",
		12.0f, kMuted);

	// 历史区：当前曲目之前的已播放段（队列顺序，最近 10 首），双击跳回。
	// 内容由 update_queue_view 按（队列版本，当前下标）变化重填；
	// 没有已播放段时整段隐藏，不占布局。
	vgui_widget* history_panel = vgui_widget_add(queue_panel, VGUI_PANEL, nullptr);
	shell.queue_history_panel = history_panel;
	vgui_widget_set_layout(history_panel, VGUI_LAYOUT_COLUMN);
	vgui_widget_set_align_items(history_panel, VGUI_ALIGN_STRETCH);
	vgui_widget_set_gap(history_panel, 4.0f);
	make_flat(history_panel);
	// 可折叠标题行：默认收起只占一行高，展开才给列表定高，不挤压主列表。
	vgui_widget* history_head = vgui_widget_add(history_panel, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(history_head, VGUI_LAYOUT_ROW);
	vgui_widget_set_align_items(history_head, VGUI_ALIGN_CENTER);
	vgui_widget_set_size(history_head, 0.0f, 26.0f);
	make_flat(history_head);
	vgui_widget_set_cursor(history_head, VGUI_CURSOR_HAND);
	shell.queue_history_label = add_label(history_head, "▸ 历史", 12.0f, kMuted);
	vgui_widget_set_input_enabled(shell.queue_history_label, 0);
	vgui_widget_on_event(history_head, on_history_toggle_click, &shell);
	shell.queue_history_list = vgui_widget_add(history_panel, VGUI_LIST, nullptr);
	vgui_widget_set_size(shell.queue_history_list, 0.0f,
		detail_list_row_height(shell.queue_history_list) * 6.0f);
	vgui_list_set_selection_mode(shell.queue_history_list, VGUI_SELECTION_SINGLE);
	vgui_list_set_empty_text(shell.queue_history_list, "暂无历史");
	vgui_list_on_activate(shell.queue_history_list, on_history_activate, &shell);
	vgui_widget_set_visible(shell.queue_history_list, 0);   // 默认折叠
	vgui_widget_set_visible(history_panel, 0);

	shell.song_list = vgui_widget_add(queue_panel, VGUI_LIST, nullptr);
	vgui_widget_set_size(shell.song_list, 0.0f, 0.0f);
	vgui_widget_set_grow(shell.song_list, 1.0f);
	vgui_list_set_selection_mode(shell.song_list, VGUI_SELECTION_MULTIPLE);
	vgui_list_set_empty_text(shell.song_list, "队列为空");
	vgui_list_on_activate(shell.song_list, on_song_activate, &shell);
	vgui_widget_on_event(shell.song_list, on_queue_context, &shell);

	// 拖拽排序：行内按住拖动即可调整顺序（松手处画出插入线）。
	vgui_list_set_row_drag(shell.song_list, queue_row_drag, &shell);
	vgui_drop_target queue_target = {};
	queue_target.can_accept = queue_can_accept;
	queue_target.hover = queue_hover;
	queue_target.drop = queue_drop;
	queue_target.user = &shell;
	vgui_widget_set_drop_target(shell.song_list, &queue_target);

	update_queue_view(shell);
}

// 主题切换：只改调色板 + 请求重建。真正的销毁/重建推迟到下一帧（见 frame），
// 因为此刻仍在 SWITCH 的事件回调里，直接销毁整棵 UI 会 use-after-free。
// 应用主题选择：调色板、外观偏好持久化、整树重建。Ctrl+T 与设置页共用。
void apply_theme_choice(Shell& shell, int index)
{
	const int idx = std::clamp(index, 0, theme_count() - 1);
	shell.theme_index = idx;
	shell.dark = kThemes[idx].dark;
	apply_palette(idx);
	if (shell.store.theme_index() != idx)
	{
		shell.store.set_theme_index(idx);
		shell.store.save();   // 低频操作，立即落盘
	}
	show_notice(shell, std::string("配色主题：") + kThemes[idx].name, 2200);
	shell.pending_ui_rebuild = true;
}

void on_theme_button(vgui_widget* widget, const vgui_event* event, void* user)
{
	(void)widget;
	if (!event || event->type != VGUI_EVENT_CLICK)
		return;
	auto* target = static_cast<std::pair<Shell*, int>*>(user);
	if (!target || !target->first)
		return;
	Shell& shell = *target->first;
	const int idx = target->second;
	if (shell.theme_index != idx)
		apply_theme_choice(shell, idx);
}

void toggle_theme(Shell& shell)
{
	apply_theme_choice(shell, (shell.theme_index + 1) % theme_count());
}

// 语言切换载荷：Shell* + 目标语言整数（0 中文 / 1 英文）。
// 复用 Shell 生命周期管理：随设置页重建回收由本模块统一持有。
void on_language_button(vgui_widget* widget, const vgui_event* event, void* user)
{
	(void)widget;
	if (!event || event->type != VGUI_EVENT_CLICK || !user)
		return;
	auto* target = static_cast<std::pair<Shell*, int>*>(user);
	if (!target || !target->first)
		return;
	Shell& shell = *target->first;
	const auto lang = target->second == 1
		? music::i18n::Language::English
		: music::i18n::Language::Chinese;
	if (music::i18n::current() == lang)
		return;
	// 先持久化，再切换 context 语言（vgui 自动重刷已绑定 key 的控件），
	// 最后整树 rebuild 兜底动态文案/菜单/弹窗，并保留队列与播放现场。
	shell.store.set_language(music::i18n::language_code(lang));
	shell.store.save();
	music::i18n::apply(shell.ui, lang);
	shell.pending_ui_rebuild = true;
}

// ---- 均衡器 ----

// 预设按经典图示 EQ 的听感取向给出（31 Hz..16 kHz 十段，dB）。
// 带明显提升的预设配了负前级，避免多段叠加削波。
struct EqPreset {
	const char* name;
	double preamp_db;
	std::array<double, music::audio::kEqBands> gains_db;
};

const EqPreset kEqPresets[] = {
	{ "平直",   0.0, { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 } },
	{ "流行",   0.0, { -1, 1, 3, 4, 3, 1, -1, -1, 1, 2 } },
	{ "摇滚",  -1.0, { 5, 4, 3, 1, -1, -1, 1, 3, 4, 5 } },
	{ "爵士",   0.0, { 3, 2, 1, 2, -1, -1, 0, 1, 3, 4 } },
	{ "古典",   0.0, { 4, 3, 2, 0, -1, -1, 0, 2, 3, 4 } },
	{ "电子",  -1.5, { 5, 4, 1, 0, -2, 1, 1, 3, 4, 5 } },
	{ "低音增强", -3.0, { 6, 5, 4, 2, 0, 0, 0, 0, 0, 0 } },
	{ "人声",   0.0, { -2, -1, 0, 2, 4, 4, 3, 1, 0, -1 } },
};

// 前置声明：对话框刷新被设置页的预设/开关回调复用。
void refresh_eq_dialog(Shell& shell);

// 均衡器设置变化：写 store（内存）+ 通知引擎（重算系数，保留滤波状态）。
// 落盘由帧循环 5 秒节流与退出强制写带走，滑杆拖动不触发 IO。
void apply_eq(Shell& shell)
{
	shell.store.set_eq(shell.eq);
	if (shell.audio)
		shell.audio->set_equalizer(shell.eq);
}

std::string format_eq_db(double db)
{
	char buf[32];
	std::snprintf(buf, sizeof(buf), "%+.1f dB", db);
	return buf;
}

// 把 shell.eq 的当前值同步到设置页已有的滑杆与标签上。预设切换 / 启用
// 开关走这里就地刷新，避免整页重建（设置页控件多，重建会带来明显卡顿）。
void refresh_eq_widgets(Shell& shell)
{
	vgui_widget_set_value(shell.eq_preamp_slider,
		static_cast<float>(shell.eq.preamp_db));
	set_text(shell.eq_preamp_label, shell.shown_eq_preamp,
		format_eq_db(shell.eq.preamp_db));
	for (int i = 0; i < music::audio::kEqBands; ++i)
	{
		const auto idx = static_cast<std::size_t>(i);
		vgui_widget_set_value(shell.eq_band_sliders[i],
			static_cast<float>(shell.eq.gains_db[idx]));
		set_text(shell.eq_gain_labels[i], shell.shown_eq_gain[idx],
			format_eq_db(shell.eq.gains_db[idx]));
	}
	if (shell.eq_status_label)
	{
		const char* text = shell.eq.enabled
			? "当前生效：输出先过前级增益，再逐段滤波"
			: "已关闭：音频直通输出，不做任何处理";
		vgui_widget_set_text(shell.eq_status_label, text);
	}
}

void on_eq_enable_value(vgui_widget* widget, float value, void* user)
{
	(void)widget;
	auto* shell = static_cast<Shell*>(user);
	if (!shell)
		return;
	const bool was = shell->eq.enabled;
	shell->eq.enabled = value > 0.5f;
	if (was == shell->eq.enabled)
		return;
	apply_eq(*shell);
	// 就地更新提示行，不再整页重建。
	refresh_eq_widgets(*shell);
}

void on_eq_preamp_value(vgui_widget* widget, float value, void* user)
{
	(void)widget;
	auto* shell = static_cast<Shell*>(user);
	if (!shell)
		return;
	shell->eq.preamp_db = value;
	apply_eq(*shell);
	set_text(shell->eq_preamp_label, shell->shown_eq_preamp,
		format_eq_db(value));
}

// 十个频段滑杆共用一个回调：用 widget 指针反查频段序号。指针只在
// 设置页存活期间有效，页面重建后数组会重新填。
void on_eq_band_value(vgui_widget* widget, float value, void* user)
{
	auto* shell = static_cast<Shell*>(user);
	if (!shell)
		return;
	for (int i = 0; i < music::audio::kEqBands; ++i)
	{
		if (shell->eq_band_sliders[i] == widget)
		{
			shell->eq.gains_db[static_cast<std::size_t>(i)] = value;
			apply_eq(*shell);
			set_text(shell->eq_gain_labels[static_cast<std::size_t>(i)],
				shell->shown_eq_gain[static_cast<std::size_t>(i)],
				format_eq_db(value));
			return;
		}
	}
}

void on_eq_preset(vgui_widget* widget, const vgui_event* event, void* user)
{
	(void)widget;
	if (!event || event->type != VGUI_EVENT_CLICK)
		return;
	auto* target = static_cast<std::pair<Shell*, const EqPreset*>*>(user);
	if (!target || !target->first || !target->second)
		return;
	Shell& shell = *target->first;
	const EqPreset& preset = *target->second;
	shell.eq.preamp_db = preset.preamp_db;
	shell.eq.gains_db = preset.gains_db;
	shell.eq.enabled = true;
	apply_eq(shell);
	// 就地同步滑杆、增益标签与提示行，不再整页重建。
	refresh_eq_widgets(shell);
	refresh_eq_dialog(shell);
}

// ---- 均衡器弹出对话框（竖排图形 EQ + 数值编辑框）----

// 把 dB 值格式化成编辑框里显示的纯数字（不带单位，便于直接编辑）。
std::string format_eq_number(double db)
{
	char buf[24];
	std::snprintf(buf, sizeof(buf), "%.1f", db);
	return buf;
}

// 编辑框只允许十进制 dB 数字：可选前导负号、数字、一个小数点。
// 其它字符（含字母、中文、第二个负号/小数点）直接丢弃；超出 ±12 dB
// 的文本回写成夹取后的值。'-'、'.'、'-.' 视为输入中的前缀，不更新数值。
bool sanitize_eq_number(const char* text, std::string& clean,
	double& value, bool& complete)
{
	clean.clear();
	value = 0.0;
	complete = false;
	if (!text)
		return true;

	bool negative = false;
	bool dot = false;
	for (const char* p = text; *p; ++p)
	{
		const char c = *p;
		if (c == '-' && !negative && clean.empty())
		{
			negative = true;
			clean.push_back(c);
		}
		else if (c >= '0' && c <= '9')
		{
			clean.push_back(c);
		}
		else if (c == '.' && !dot)
		{
			dot = true;
			clean.push_back(c);
		}
	}

	const bool has_digit = std::any_of(clean.begin(), clean.end(),
		[](char c) { return c >= '0' && c <= '9'; });
	if (!has_digit)
		return true;   // 空 / "-" / "." / "-."：保留前缀，等用户继续输入

	char* end = nullptr;
	const double parsed = std::strtod(clean.c_str(), &end);
	if (end == clean.c_str() || *end != '\0')
		return true;   // 理论上不会发生，保守跳过
	const double clamped = std::clamp(parsed, -12.0, 12.0);
	if (clamped != parsed)
		clean = format_eq_number(clamped);
	value = clamped;
	complete = true;
	return true;
}

// 数值框编辑：先过滤非法字符/越界值，再写工作副本、即时应用到引擎，
// 并同步对应竖排滑杆。完整数字不回写文本，避免打断光标；只有被过滤
// 或夹取时才用 vgui_edit_set_text 改写（它不会再次触发文本回调）。
void on_eq_edit_text(vgui_widget* widget, const char* text, void* user)
{
	auto* target = static_cast<std::pair<Shell*, int>*>(user);
	if (!target || !target->first)
		return;
	Shell& shell = *target->first;

	std::string clean;
	double db = 0.0;
	bool complete = false;
	sanitize_eq_number(text, clean, db, complete);
	if (text && clean != text)
		vgui_edit_set_text(widget, clean.c_str());
	if (!complete)
		return;

	const int band = target->second;
	const std::string shown = format_eq_number(db);
	if (band < 0)
	{
		shell.eq.preamp_db = db;
		shell.eq_dialog_shown_preamp = shown;
		vgui_widget_set_value(shell.eq_dialog_preamp_slider,
			static_cast<float>(db));
	}
	else if (band < music::audio::kEqBands)
	{
		shell.eq.gains_db[static_cast<std::size_t>(band)] = db;
		shell.eq_dialog_shown_band[static_cast<std::size_t>(band)] = shown;
		vgui_widget_set_value(shell.eq_dialog_band_sliders[band],
			static_cast<float>(db));
	}
	apply_eq(shell);
	// 设置页若仍显示，也同步过去（指针为空时 set_text 自动跳过）。
	refresh_eq_widgets(shell);
}

// 竖排滑杆：从 widget 反查频段序号，写工作副本并同步底端数值框。
void on_eq_dialog_slider_value(vgui_widget* widget, float value, void* user)
{
	auto* shell = static_cast<Shell*>(user);
	if (!shell)
		return;
	if (widget == shell->eq_dialog_preamp_slider)
	{
		shell->eq.preamp_db = value;
		set_text(shell->eq_dialog_preamp_edit, shell->eq_dialog_shown_preamp,
			format_eq_number(value));
	}
	else
	{
		for (int i = 0; i < music::audio::kEqBands; ++i)
		{
			if (shell->eq_dialog_band_sliders[i] != widget)
				continue;
			shell->eq.gains_db[static_cast<std::size_t>(i)] = value;
			set_text(shell->eq_dialog_band_edits[i],
				shell->eq_dialog_shown_band[static_cast<std::size_t>(i)],
				format_eq_number(value));
			break;
		}
	}
	apply_eq(*shell);
	refresh_eq_widgets(*shell);
}

// 对话框内的启用开关：与设置页开关等价，就地刷新两个页面。
void on_eq_dialog_enable_value(vgui_widget* widget, float value, void* user)
{
	(void)widget;
	auto* shell = static_cast<Shell*>(user);
	if (!shell)
		return;
	shell->eq.enabled = value > 0.5f;
	apply_eq(*shell);
	refresh_eq_widgets(*shell);
	refresh_eq_dialog(*shell);
}

// 把 shell.eq 同步到对话框的竖排滑杆、数值框与启用开关。
void refresh_eq_dialog(Shell& shell)
{
	if (!shell.eq_dialog)
		return;
	if (shell.eq_dialog_enable)
		vgui_widget_set_value(shell.eq_dialog_enable,
			shell.eq.enabled ? 1.0f : 0.0f);
	// 播放器栏入口图标随启用状态高亮（设置页重建后需重新取指针）。
	if (shell.eq_launcher_icon)
		vgui_widget_set_text_color(shell.eq_launcher_icon,
			shell.eq.enabled ? kAccent : kMuted);
	if (shell.eq_dialog_preamp_slider)
	{
		vgui_widget_set_value(shell.eq_dialog_preamp_slider,
			static_cast<float>(shell.eq.preamp_db));
		set_text(shell.eq_dialog_preamp_edit, shell.eq_dialog_shown_preamp,
			format_eq_number(shell.eq.preamp_db));
	}
	for (int i = 0; i < music::audio::kEqBands; ++i)
	{
		const auto idx = static_cast<std::size_t>(i);
		if (shell.eq_dialog_band_sliders[i])
			vgui_widget_set_value(shell.eq_dialog_band_sliders[i],
				static_cast<float>(shell.eq.gains_db[idx]));
		set_text(shell.eq_dialog_band_edits[i], shell.eq_dialog_shown_band[idx],
			format_eq_number(shell.eq.gains_db[idx]));
	}
}

// 对话框内一列：频点标签 + 竖直滑杆 + 底端数值框。
void add_eq_dialog_column(Shell& shell, vgui_widget* parent,
	const char* title, int band, vgui_widget** out_slider,
	vgui_widget** out_edit)
{
	vgui_widget* col = vgui_widget_add(parent, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(col, VGUI_LAYOUT_COLUMN);
	vgui_widget_set_align_items(col, VGUI_ALIGN_CENTER);
	vgui_widget_set_justify(col, VGUI_JUSTIFY_CENTER);
	vgui_widget_set_size(col, 56.0f, 0.0f);
	make_flat(col);

	vgui_widget* cap = add_label(col, title, 11.0f, kMuted);
	vgui_widget_set_text_align(cap, 0.5f, 0.5f);
	vgui_widget_set_input_enabled(cap, 0);

	vgui_widget* slider = vgui_widget_add(col, VGUI_SLIDER, nullptr);
	vgui_widget_set_vertical(slider, 1);
	vgui_widget_set_size(slider, 26.0f, 180.0f);
	vgui_widget_set_range(slider, -12.0f, 12.0f);
	vgui_widget_set_step(slider, 0.5f);
	vgui_widget_set_value(slider, band < 0
		? static_cast<float>(shell.eq.preamp_db)
		: static_cast<float>(shell.eq.gains_db[static_cast<std::size_t>(band)]));
	vgui_widget_set_accent(slider, kAccent);
	vgui_widget_on_value(slider, on_eq_dialog_slider_value, &shell);

	vgui_widget* edit = vgui_widget_add(col, VGUI_EDIT, nullptr);
	vgui_widget_set_size(edit, 50.0f, 26.0f);
	vgui_widget_set_rounding(edit, 6.0f);
	vgui_widget_set_background(edit, pick(0xFF10141C, 0xFFFFFFFF));
	vgui_widget_set_border(edit, kBorder, 1.0f);
	vgui_widget_set_text_align(edit, 0.5f, 0.5f);
	auto* target = new std::pair<Shell*, int>{ &shell, band };
	shell.eq_dialog_edit_targets.emplace_back(target);
	const std::string shown = format_eq_number(band < 0
		? shell.eq.preamp_db
		: shell.eq.gains_db[static_cast<std::size_t>(band)]);
	if (band < 0)
		shell.eq_dialog_shown_preamp = shown;
	else
		shell.eq_dialog_shown_band[static_cast<std::size_t>(band)] = shown;
	vgui_edit_set_text(edit, shown.c_str());
	vgui_widget_on_text(edit, on_eq_edit_text, target);

	*out_slider = slider;
	*out_edit = edit;
}

void on_eq_dialog_close(vgui_widget* widget, const vgui_event* event,
	void* user)
{
	(void)widget;
	if (!event || event->type != VGUI_EVENT_CLICK || !user)
		return;
	vgui_modal_close(static_cast<Shell*>(user)->ui, VGUI_MODAL_RESULT_CANCEL);
}

// 首次打开时构建均衡器对话框（游离面板，只建一次）。
void build_eq_dialog(Shell& shell)
{
	if (shell.eq_dialog)
		return;
	vgui_widget* panel = vgui_widget_create(shell.ui, VGUI_PANEL, nullptr);
	if (!panel)
		return;
	vgui_widget_set_id(panel, "music.eq.dialog");
	vgui_widget_set_layout(panel, VGUI_LAYOUT_COLUMN);
	vgui_widget_set_align_items(panel, VGUI_ALIGN_STRETCH);
	vgui_widget_set_size(panel, 780.0f, 430.0f);
	vgui_widget_set_padding(panel, 18.0f, 14.0f, 18.0f, 14.0f);
	vgui_widget_set_gap(panel, 10.0f);
	vgui_widget_set_background(panel, kCard);
	vgui_widget_set_rounding(panel, kRadiusCard);
	vgui_widget_set_border(panel, kBorder, 1.0f);
	shell.eq_dialog = panel;

	vgui_widget* title = add_label(panel, "均衡器", 18.0f, kText);
	vgui_widget_set_font_weight(title, VGUI_FONT_WEIGHT_SEMI_BOLD);
	add_label(panel, "拖动竖排滑杆或直接在下方输入 dB 数值，改动即时生效",
		12.0f, kMuted);

	vgui_widget* enable_row = vgui_widget_add(panel, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(enable_row, VGUI_LAYOUT_ROW);
	vgui_widget_set_align_items(enable_row, VGUI_ALIGN_CENTER);
	vgui_widget_set_justify(enable_row, VGUI_JUSTIFY_SPACE_BETWEEN);
	vgui_widget_set_size(enable_row, 0.0f, 44.0f);
	make_flat(enable_row);
	add_label(enable_row, "启用均衡器", 14.0f, kText);
	shell.eq_dialog_enable = vgui_widget_add(enable_row, VGUI_SWITCH, nullptr);
	vgui_widget_set_size(shell.eq_dialog_enable, 44.0f, 24.0f);
	vgui_widget_set_value(shell.eq_dialog_enable,
		shell.eq.enabled ? 1.0f : 0.0f);
	vgui_widget_on_value(shell.eq_dialog_enable,
		on_eq_dialog_enable_value, &shell);

	// 预设按钮一行。
	vgui_widget* presets = vgui_widget_add(panel, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(presets, VGUI_LAYOUT_ROW);
	vgui_widget_set_align_items(presets, VGUI_ALIGN_CENTER);
	vgui_widget_set_gap(presets, 6.0f);
	vgui_widget_set_size(presets, 0.0f, 44.0f);
	make_flat(presets);
	for (const auto& preset : kEqPresets)
	{
		auto* target = new std::pair<Shell*, const EqPreset*>{ &shell, &preset };
		shell.eq_dialog_preset_targets.emplace_back(target);
		vgui_widget* button = add_outlined_button(presets, preset.name,
			on_eq_preset, target);
		vgui_widget_set_size(button, 78.0f, 28.0f);
	}

	// 竖排区：前级 + 10 个频段，每列「标签 / 竖直滑杆 / 数值框」。
	vgui_widget* columns = vgui_widget_add(panel, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(columns, VGUI_LAYOUT_ROW);
	vgui_widget_set_align_items(columns, VGUI_ALIGN_CENTER);
	vgui_widget_set_justify(columns, VGUI_JUSTIFY_CENTER);
	vgui_widget_set_gap(columns, 4.0f);
	vgui_widget_set_size(columns, 0.0f, 0.0f);
	make_flat(columns);
	add_eq_dialog_column(shell, columns, "前级", -1,
		&shell.eq_dialog_preamp_slider, &shell.eq_dialog_preamp_edit);
	for (int i = 0; i < music::audio::kEqBands; ++i)
	{
		const double f = music::audio::kEqBandFreqs[static_cast<std::size_t>(i)];
		char freq[16];
		std::snprintf(freq, sizeof(freq), f >= 1000.0 ? "%.0fk" : "%.0f",
			f >= 1000.0 ? f / 1000.0 : f);
		add_eq_dialog_column(shell, columns, freq, i,
			&shell.eq_dialog_band_sliders[i],
			&shell.eq_dialog_band_edits[i]);
	}

	vgui_widget* footer = vgui_widget_add(panel, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(footer, VGUI_LAYOUT_ROW);
	vgui_widget_set_justify(footer, VGUI_JUSTIFY_END);
	vgui_widget_set_align_items(footer, VGUI_ALIGN_CENTER);
	// 与描边按钮留出上下各 5px，避免 1px 边框被父面板裁剪。
	vgui_widget_set_size(footer, 0.0f, 44.0f);
	make_flat(footer);
	add_outlined_button(footer, "关闭", on_eq_dialog_close, &shell);
	refresh_eq_dialog(shell);
}

// 打开均衡器对话框：从播放器栏或设置页入口调用。
void open_eq_dialog(Shell& shell)
{
	if (vgui_modal_active(shell.ui))
		return;
	build_eq_dialog(shell);
	if (!shell.eq_dialog)
		return;
	refresh_eq_dialog(shell);
	vgui_modal_options options;
	vgui_modal_options_default(&options);
	options.close_on_escape = 1;
	options.close_on_backdrop = 1;
	options.dim_background = 1;
	options.destroy_on_close = 0;
	options.escape_result = VGUI_MODAL_RESULT_CANCEL;
	options.backdrop_result = VGUI_MODAL_RESULT_CANCEL;
	if (vgui_modal_show(shell.ui, shell.eq_dialog, &options))
		vgui_modal_set_drag_handle(shell.ui, shell.eq_dialog);
}

// 播放器栏均衡器图标点击：弹出配置对话框。
void on_eq_launcher_click(vgui_widget* widget, const vgui_event* event,
	void* user)
{
	(void)widget;
	if (!event || event->type != VGUI_EVENT_CLICK || !user)
		return;
	open_eq_dialog(*static_cast<Shell*>(user));
}

// ---- 标签编辑对话框（字段：标题/艺术家/专辑/专辑艺术家/流派/年份/音轨号/碟号）----
void on_tag_dialog_close(vgui_widget* widget, const vgui_event* event, void* user)
{
	(void)widget;
	if (!event || event->type != VGUI_EVENT_CLICK || !user)
		return;
	vgui_modal_close(static_cast<Shell*>(user)->ui, VGUI_MODAL_RESULT_CANCEL);
}

void on_tag_cover_pick_click(vgui_widget* widget, const vgui_event* event, void* user)
{
	(void)widget;
	if (!event || event->type != VGUI_EVENT_CLICK || !user)
		return;
	auto* shell = static_cast<Shell*>(user);
	vgui::file_dialog_options options;
	options.title = "选择封面图片";
	options.accept_label = "选择";
	options.cancel_label = "取消";
	options.filters = {
		{ "图片文件", "*.png;*.jpg;*.jpeg" },
		{ "所有文件", "*" },
	};
	Shell* target = shell;
	const bool shown = vgui::open_file(options,
		[target](const vgui::file_dialog_result& result)
		{
			if (result.failed())
			{
				show_notice(*target, TZ("打开文件失败：") + result.error, 4000);
				return;
			}
			if (!result.ok() || result.paths.empty())
				return;
			target->tag_cover_path = result.paths[0];
			target->tag_cover_clear = false;
			if (target->tag_cover_label)
			{
				const std::string name = music::library::path_to_utf8(
					music::library::path_from_utf8(result.paths[0]).filename());
				vgui_widget_set_text(target->tag_cover_label, name.c_str());
			}
		});
	if (!shown)
		show_notice(*shell, "系统文件对话框不可用", 4000);
}

void on_tag_cover_remove_click(vgui_widget* widget, const vgui_event* event, void* user)
{
	(void)widget;
	if (!event || event->type != VGUI_EVENT_CLICK || !user)
		return;
	auto* shell = static_cast<Shell*>(user);
	shell->tag_cover_path.clear();
	shell->tag_cover_clear = true;
	if (shell->tag_cover_label)
		vgui_widget_set_text(shell->tag_cover_label, TZ("将移除内嵌封面"));
}

void on_tag_save_click(vgui_widget* widget, const vgui_event* event, void* user)
{
	(void)widget;
	if (!event || event->type != VGUI_EVENT_CLICK || !user)
		return;
	auto* shell = static_cast<Shell*>(user);
	auto text = [shell](int i)
	{
		const char* s = shell->tag_edits[i] ? vgui_edit_get_text(shell->tag_edits[i]) : nullptr;
		return std::string(s ? s : "");
	};
	music::library::Track fields;
	fields.title = text(0);
	fields.artist = text(1);
	fields.album = text(2);
	fields.album_artist = text(3);
	fields.genre = text(4);
	fields.year = std::atoi(text(5).c_str());
	fields.track_no = std::atoi(text(6).c_str());
	fields.disc_no = std::atoi(text(7).c_str());
	std::string error;
	if (!shell->library.update_tags(shell->tag_edit_id, fields, &error))
	{
		show_notice(*shell, TZ("标签保存失败：") + error, 4000);
		return;
	}
	// 封面在标签写成功后连带处理；封面失败不回滚标签，明确提示部分成功。
	std::string cover_error;
	bool cover_failed = false;
	if (shell->tag_cover_clear)
		cover_failed = !shell->library.update_cover(shell->tag_edit_id, "", &cover_error);
	else if (!shell->tag_cover_path.empty())
		cover_failed = !shell->library.update_cover(
			shell->tag_edit_id, shell->tag_cover_path, &cover_error);
	vgui_modal_close(shell->ui, VGUI_MODAL_RESULT_CONFIRM);
	if (cover_failed)
		show_notice(*shell, TZ("标签已保存，封面更新失败：") + cover_error, 4500);
	else
		show_notice(*shell, "标签已保存", 2500);
	shell->pending_ui_rebuild = true;
}

void build_tag_dialog(Shell& shell)
{
	if (shell.tag_dialog)
		return;
	vgui_widget* panel = vgui_widget_create(shell.ui, VGUI_PANEL, nullptr);
	if (!panel)
		return;
	vgui_widget_set_id(panel, "music.tag.dialog");
	vgui_widget_set_layout(panel, VGUI_LAYOUT_COLUMN);
	vgui_widget_set_align_items(panel, VGUI_ALIGN_STRETCH);
	vgui_widget_set_size(panel, 480.0f, 500.0f);
	vgui_widget_set_padding(panel, 18.0f, 14.0f, 18.0f, 14.0f);
	vgui_widget_set_gap(panel, 8.0f);
	vgui_widget_set_background(panel, kCard);
	vgui_widget_set_rounding(panel, kRadiusCard);
	vgui_widget_set_border(panel, kBorder, 1.0f);
	shell.tag_dialog = panel;

	vgui_widget* title = add_label(panel, "编辑标签", 18.0f, kText);
	vgui_widget_set_font_weight(title, VGUI_FONT_WEIGHT_SEMI_BOLD);
	add_label(panel, "保存后直接写入音频文件标签；留空表示清空该字段", 12.0f, kMuted);

	const char* labels[8] = { "标题", "艺术家", "专辑", "专辑艺术家", "流派", "年份", "音轨号", "碟号" };
	for (int i = 0; i < 8; ++i)
	{
		vgui_widget* row = vgui_widget_add(panel, VGUI_PANEL, nullptr);
		vgui_widget_set_layout(row, VGUI_LAYOUT_ROW);
		vgui_widget_set_align_items(row, VGUI_ALIGN_CENTER);
		vgui_widget_set_size(row, 0.0f, 38.0f);
		vgui_widget_set_gap(row, 10.0f);
		make_flat(row);
		vgui_widget* label = add_label(row, labels[i], 13.0f, kText);
		vgui_widget_set_size(label, 76.0f, 0.0f);
		vgui_widget* edit = vgui_widget_add(row, VGUI_EDIT, nullptr);
		vgui_widget_set_grow(edit, 1.0f);
		vgui_widget_set_size(edit, 0.0f, 30.0f);
		vgui_widget_set_rounding(edit, 8.0f);
		vgui_widget_set_background(edit, pick(0xFF10141C, 0xFFFFFFFF));
		vgui_widget_set_border(edit, kBorder, 1.0f);
		shell.tag_edits[i] = edit;
	}

	{
		vgui_widget* row = vgui_widget_add(panel, VGUI_PANEL, nullptr);
		vgui_widget_set_layout(row, VGUI_LAYOUT_ROW);
		vgui_widget_set_align_items(row, VGUI_ALIGN_CENTER);
		vgui_widget_set_size(row, 0.0f, 38.0f);
		vgui_widget_set_gap(row, 8.0f);
		make_flat(row);
		vgui_widget* label = add_label(row, "封面", 13.0f, kText);
		vgui_widget_set_size(label, 76.0f, 0.0f);
		shell.tag_cover_label = add_label(row, "保持原封面", 12.0f, kMuted);
		vgui_widget_set_grow(shell.tag_cover_label, 1.0f);
		vgui_widget_set_max_size(shell.tag_cover_label, 220.0f, 0.0f);
		add_outlined_button(row, "选择…", on_tag_cover_pick_click, &shell);
		add_outlined_button(row, "移除", on_tag_cover_remove_click, &shell);
	}

	vgui_widget* footer = vgui_widget_add(panel, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(footer, VGUI_LAYOUT_ROW);
	vgui_widget_set_justify(footer, VGUI_JUSTIFY_END);
	vgui_widget_set_align_items(footer, VGUI_ALIGN_CENTER);
	vgui_widget_set_gap(footer, 8.0f);
	vgui_widget_set_size(footer, 0.0f, 44.0f);
	make_flat(footer);
	add_outlined_button(footer, "取消", on_tag_dialog_close, &shell);
	add_outlined_button(footer, "保存", on_tag_save_click, &shell);
}

void open_tag_dialog(Shell& shell, std::uint64_t track_id)
{
	if (vgui_modal_active(shell.ui))
		return;
	const auto* t = shell.library.find_by_id(track_id);
	if (!t)
		return;
	build_tag_dialog(shell);
	if (!shell.tag_dialog)
		return;
	shell.tag_edit_id = track_id;
	shell.tag_cover_path.clear();
	shell.tag_cover_clear = false;
	if (shell.tag_cover_label)
		vgui_widget_set_text(shell.tag_cover_label, TZ("保持原封面"));
	const std::string values[8] = { t->title, t->artist, t->album, t->album_artist,
		t->genre, t->year > 0 ? std::to_string(t->year) : "",
		t->track_no > 0 ? std::to_string(t->track_no) : "",
		t->disc_no > 0 ? std::to_string(t->disc_no) : "" };
	for (int i = 0; i < 8; ++i)
	{
		if (shell.tag_edits[i])
			vgui_edit_set_text(shell.tag_edits[i], values[i].c_str());
	}
	vgui_modal_options options;
	vgui_modal_options_default(&options);
	options.close_on_escape = 1;
	options.close_on_backdrop = 1;
	options.dim_background = 1;
	options.destroy_on_close = 0;
	options.escape_result = VGUI_MODAL_RESULT_CANCEL;
	options.backdrop_result = VGUI_MODAL_RESULT_CANCEL;
	if (vgui_modal_show(shell.ui, shell.tag_dialog, &options))
		vgui_modal_set_drag_handle(shell.ui, shell.tag_dialog);
}

// ---- 智能歌单新建对话框 ----
const char* smart_kind_name(int kind)
{
	switch (kind)
	{
	case 1: return "艺术家包含";
	case 2: return "播放次数至少";
	case 3: return "年份至少";
	case 4: return "最近添加天内";
	default: return "流派包含";
	}
}

const char* smart_kind_hint(int kind)
{
	switch (kind)
	{
	case 1: return "在文本条件填艺术家关键词（留空=全部）";
	case 2: return "在数值条件填最小播放次数";
	case 3: return "在数值条件填最早年份";
	case 4: return "在数值条件填天数，自动纳入这段时间内添加的曲目";
	default: return "在文本条件填流派关键词（留空=全部）";
	}
}

void refresh_smart_kind_labels(Shell& shell)
{
	if (shell.smart_kind_label)
		vgui_widget_set_text(shell.smart_kind_label, TZ(smart_kind_name(shell.smart_kind)));
	if (shell.smart_kind_hint)
		vgui_widget_set_text(shell.smart_kind_hint, TZ(smart_kind_hint(shell.smart_kind)));
}

void on_smart_kind_cycle(vgui_widget* widget, const vgui_event* event, void* user)
{
	(void)widget;
	if (!event || event->type != VGUI_EVENT_CLICK || !user)
		return;
	auto* shell = static_cast<Shell*>(user);
	shell->smart_kind = (shell->smart_kind + 1) % 5;
	refresh_smart_kind_labels(*shell);
}

void on_smart_dialog_close(vgui_widget* widget, const vgui_event* event, void* user)
{
	(void)widget;
	if (!event || event->type != VGUI_EVENT_CLICK || !user)
		return;
	vgui_modal_close(static_cast<Shell*>(user)->ui, VGUI_MODAL_RESULT_CANCEL);
}

void on_smart_create_click(vgui_widget* widget, const vgui_event* event, void* user)
{
	(void)widget;
	if (!event || event->type != VGUI_EVENT_CLICK || !user)
		return;
	auto* shell = static_cast<Shell*>(user);
	auto text = [](vgui_widget* edit)
	{
		const char* s = edit ? vgui_edit_get_text(edit) : nullptr;
		return std::string(s ? s : "");
	};
	const std::uint64_t id = shell->store.create_smart_playlist(
		text(shell->smart_name_edit), shell->smart_kind,
		text(shell->smart_text_edit), std::atoi(text(shell->smart_number_edit).c_str()));
	persist_now(*shell);
	shell->selected_playlist_id = id;
	vgui_modal_close(shell->ui, VGUI_MODAL_RESULT_CONFIRM);
	show_notice(*shell, "已新建智能歌单", 2500);
	shell->pending_ui_rebuild = true;
}

void build_smart_dialog(Shell& shell)
{
	if (shell.smart_dialog)
		return;
	vgui_widget* panel = vgui_widget_create(shell.ui, VGUI_PANEL, nullptr);
	if (!panel)
		return;
	vgui_widget_set_id(panel, "music.smart.dialog");
	vgui_widget_set_layout(panel, VGUI_LAYOUT_COLUMN);
	vgui_widget_set_align_items(panel, VGUI_ALIGN_STRETCH);
	vgui_widget_set_size(panel, 480.0f, 380.0f);
	vgui_widget_set_padding(panel, 18.0f, 14.0f, 18.0f, 14.0f);
	vgui_widget_set_gap(panel, 8.0f);
	vgui_widget_set_background(panel, kCard);
	vgui_widget_set_rounding(panel, kRadiusCard);
	vgui_widget_set_border(panel, kBorder, 1.0f);
	shell.smart_dialog = panel;

	vgui_widget* title = add_label(panel, "新建智能歌单", 18.0f, kText);
	vgui_widget_set_font_weight(title, VGUI_FONT_WEIGHT_SEMI_BOLD);
	add_label(panel, "曲目按规则从曲库自动生成，不能手动增删", 12.0f, kMuted);

	auto add_edit_row = [&](const char* label, vgui_widget** out)
	{
		vgui_widget* row = vgui_widget_add(panel, VGUI_PANEL, nullptr);
		vgui_widget_set_layout(row, VGUI_LAYOUT_ROW);
		vgui_widget_set_align_items(row, VGUI_ALIGN_CENTER);
		vgui_widget_set_size(row, 0.0f, 38.0f);
		vgui_widget_set_gap(row, 10.0f);
		make_flat(row);
		vgui_widget* text_label = add_label(row, label, 13.0f, kText);
		vgui_widget_set_size(text_label, 76.0f, 0.0f);
		vgui_widget* edit = vgui_widget_add(row, VGUI_EDIT, nullptr);
		vgui_widget_set_grow(edit, 1.0f);
		vgui_widget_set_size(edit, 0.0f, 30.0f);
		vgui_widget_set_rounding(edit, 8.0f);
		vgui_widget_set_background(edit, pick(0xFF10141C, 0xFFFFFFFF));
		vgui_widget_set_border(edit, kBorder, 1.0f);
		*out = edit;
	};
	add_edit_row("名称", &shell.smart_name_edit);
	vgui_edit_set_placeholder(shell.smart_name_edit, "智能歌单");

	vgui_widget* kind_row = vgui_widget_add(panel, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(kind_row, VGUI_LAYOUT_ROW);
	vgui_widget_set_align_items(kind_row, VGUI_ALIGN_CENTER);
	vgui_widget_set_size(kind_row, 0.0f, 38.0f);
	vgui_widget_set_gap(kind_row, 10.0f);
	make_flat(kind_row);
	vgui_widget* kind_title = add_label(kind_row, "规则类型", 13.0f, kText);
	vgui_widget_set_size(kind_title, 76.0f, 0.0f);
	shell.smart_kind_label = add_label(kind_row, "", 14.0f, kText);
	vgui_widget_set_grow(shell.smart_kind_label, 1.0f);
	add_outlined_button(kind_row, "切换", on_smart_kind_cycle, &shell);
	shell.smart_kind_hint = add_label(panel, "", 12.0f, kMuted);

	add_edit_row("文本条件", &shell.smart_text_edit);
	add_edit_row("数值条件", &shell.smart_number_edit);

	vgui_widget* footer = vgui_widget_add(panel, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(footer, VGUI_LAYOUT_ROW);
	vgui_widget_set_justify(footer, VGUI_JUSTIFY_END);
	vgui_widget_set_align_items(footer, VGUI_ALIGN_CENTER);
	vgui_widget_set_gap(footer, 8.0f);
	vgui_widget_set_size(footer, 0.0f, 44.0f);
	make_flat(footer);
	add_outlined_button(footer, "取消", on_smart_dialog_close, &shell);
	add_outlined_button(footer, "创建", on_smart_create_click, &shell);
	refresh_smart_kind_labels(shell);
}

void open_smart_dialog(Shell& shell)
{
	if (!shell.ui || vgui_modal_active(shell.ui))
		return;
	build_smart_dialog(shell);
	if (!shell.smart_dialog)
		return;
	shell.smart_kind = 0;
	refresh_smart_kind_labels(shell);
	if (shell.smart_name_edit)
		vgui_edit_set_text(shell.smart_name_edit, "");
	if (shell.smart_text_edit)
		vgui_edit_set_text(shell.smart_text_edit, "");
	if (shell.smart_number_edit)
		vgui_edit_set_text(shell.smart_number_edit, "");
	vgui_modal_options options;
	vgui_modal_options_default(&options);
	options.close_on_escape = 1;
	options.close_on_backdrop = 1;
	options.dim_background = 1;
	options.destroy_on_close = 0;
	options.escape_result = VGUI_MODAL_RESULT_CANCEL;
	options.backdrop_result = VGUI_MODAL_RESULT_CANCEL;
	if (vgui_modal_show(shell.ui, shell.smart_dialog, &options))
		vgui_modal_set_drag_handle(shell.ui, shell.smart_dialog);
}

// 交叉淡化设置变化：写 store（内存）+ 通知引擎。滑杆拖动靠 5 秒节流
// 落盘；开关是结构性设置，切换立即落盘。
void apply_crossfade(Shell& shell)
{
	shell.store.set_crossfade(shell.crossfade);
	if (shell.audio)
		shell.audio->set_crossfade(shell.crossfade.enabled,
			shell.crossfade.seconds);
}

std::string format_crossfade_sec(double seconds)
{
	char buf[32];
	std::snprintf(buf, sizeof(buf), "%.1f 秒", seconds);
	return buf;
}

void on_crossfade_toggle(vgui_widget* widget, float value, void* user)
{
	(void)widget;
	auto* shell = static_cast<Shell*>(user);
	if (!shell)
		return;
	shell->crossfade.enabled = value > 0.5f;
	apply_crossfade(*shell);
	persist_now(*shell);
	// 提示行文案（生效中/已关闭）要跟着变。
	shell->pending_content_rebuild = true;
}

void on_crossfade_seconds(vgui_widget* widget, float value, void* user)
{
	(void)widget;
	auto* shell = static_cast<Shell*>(user);
	if (!shell)
		return;
	shell->crossfade.seconds = value;
	apply_crossfade(*shell);
	set_text(shell->crossfade_sec_label, shell->shown_crossfade_sec,
		format_crossfade_sec(value));
}

// ---- MIDI 调音（实验）----

struct MidiParamControl {
	const char* label;
	float min_value;
	float max_value;
	float step;
};

const MidiParamControl kMidiParamControls[music::audio::kVoiceParamCount] = {
	{ "谐波数", 1.0f, 16.0f, 1.0f },
	{ "亮度", 0.0f, 1.0f, 0.01f },
	{ "失谐", 0.0f, 50.0f, 1.0f },
	{ "颤音深度", 0.0f, 1.0f, 0.01f },
	{ "颤音速率", 0.0f, 12.0f, 0.1f },
	{ "起音", 0.0f, 2000.0f, 10.0f },
	{ "衰减", 0.0f, 2000.0f, 10.0f },
	{ "延音", 0.0f, 1.0f, 0.01f },
	{ "释放", 0.0f, 3000.0f, 10.0f },
	{ "声像", -1.0f, 1.0f, 0.01f },
	{ "电平", 0.0f, 1.0f, 0.01f },
};

double midi_param_value(const music::audio::VoiceParams& p, int index)
{
	switch (index)
	{
	case 0: return static_cast<double>(p.harmonics);
	case 1: return p.brightness;
	case 2: return p.detune_cents;
	case 3: return p.vibrato_depth;
	case 4: return p.vibrato_rate;
	case 5: return p.attack_ms;
	case 6: return p.decay_ms;
	case 7: return p.sustain;
	case 8: return p.release_ms;
	case 9: return p.pan;
	default: return p.level;
	}
}

void set_midi_param_value(music::audio::VoiceParams& p, int index, double value)
{
	switch (index)
	{
	case 0: p.harmonics = static_cast<int>(value); break;
	case 1: p.brightness = value; break;
	case 2: p.detune_cents = value; break;
	case 3: p.vibrato_depth = value; break;
	case 4: p.vibrato_rate = value; break;
	case 5: p.attack_ms = value; break;
	case 6: p.decay_ms = value; break;
	case 7: p.sustain = value; break;
	case 8: p.release_ms = value; break;
	case 9: p.pan = value; break;
	default: p.level = value; break;
	}
}

std::string format_midi_param(int index, double value)
{
	char buf[32];
	switch (index)
	{
	case 0:
		std::snprintf(buf, sizeof(buf), "%d 谐波", static_cast<int>(value));
		break;
	case 2:
		std::snprintf(buf, sizeof(buf), "%.0f cent", value);
		break;
	case 4:
		std::snprintf(buf, sizeof(buf), "%.1f Hz", value);
		break;
	case 5: case 6: case 8:
		std::snprintf(buf, sizeof(buf), "%.0f ms", value);
		break;
	case 9:
		if (value < -0.02)
			std::snprintf(buf, sizeof(buf), "左 %.0f%%", -value * 100.0);
		else if (value > 0.02)
			std::snprintf(buf, sizeof(buf), "右 %.0f%%", value * 100.0);
		else
			std::snprintf(buf, sizeof(buf), "居中");
		break;
	default:
		std::snprintf(buf, sizeof(buf), "%.0f%%", value * 100.0);
		break;
	}
	return buf;
}

void apply_midi_tuning(Shell& shell)
{
	shell.store.set_midi_tuning(shell.midi_tuning);
	// 推送到播放引擎：调音参数作用于其后 prepare 的 MIDI 曲目。
	if (shell.audio)
		shell.audio->set_midi_config(shell.store.midi_config());
}

music::audio::VoiceParams& midi_current_voice(Shell& shell)
{
	const int index = std::clamp(shell.midi_tuning.current_family, 0,
		music::audio::kTimbreFamilyCount - 1);
	return shell.midi_tuning.voices[static_cast<std::size_t>(index)];
}

void on_midi_family_click(vgui_widget* widget, const vgui_event* event, void* user)
{
	if (!event || event->type != VGUI_EVENT_CLICK)
		return;
	auto* shell = static_cast<Shell*>(user);
	if (!shell)
		return;
	for (int i = 0; i < music::audio::kTimbreFamilyCount; ++i)
	{
		if (shell->midi_family_buttons[i] == widget)
		{
			shell->midi_tuning.current_family = i;
			apply_midi_tuning(*shell);
			shell->pending_content_rebuild = true;
			return;
		}
	}
}

void on_midi_scale_click(vgui_widget* widget, const vgui_event* event, void* user)
{
	if (!event || event->type != VGUI_EVENT_CLICK)
		return;
	auto* shell = static_cast<Shell*>(user);
	if (!shell)
		return;
	for (int i = 0; i < 3; ++i)
	{
		if (shell->midi_scale_buttons[i] == widget)
		{
			shell->midi_tuning.scale = music::audio::tuning_system_from_index(i);
			apply_midi_tuning(*shell);
			shell->pending_content_rebuild = true;
			return;
		}
	}
}

void on_midi_param_value(vgui_widget* widget, float value, void* user)
{
	auto* shell = static_cast<Shell*>(user);
	if (!shell)
		return;
	for (int i = 0; i < music::audio::kVoiceParamCount; ++i)
	{
		if (shell->midi_param_sliders[i] == widget)
		{
			set_midi_param_value(midi_current_voice(*shell), i, value);
			apply_midi_tuning(*shell);
			set_text(shell->midi_param_labels[i], shell->shown_midi_param[i],
				format_midi_param(i, value));
			return;
		}
	}
}

void on_midi_a4_value(vgui_widget* widget, float value, void* user)
{
	(void)widget;
	auto* shell = static_cast<Shell*>(user);
	if (!shell)
		return;
	shell->midi_tuning.a4_hz = value;
	apply_midi_tuning(*shell);
	char buf[32];
	std::snprintf(buf, sizeof(buf), "%.0f Hz", value);
	set_text(shell->midi_a4_label, shell->shown_midi_a4, buf);
}

void on_midi_gain_value(vgui_widget* widget, float value, void* user)
{
	(void)widget;
	auto* shell = static_cast<Shell*>(user);
	if (!shell)
		return;
	shell->midi_tuning.master_gain = value;
	apply_midi_tuning(*shell);
	char buf[32];
	std::snprintf(buf, sizeof(buf), "%.0f%%", value * 100.0);
	set_text(shell->midi_gain_label, shell->shown_midi_gain, buf);
}

void on_midi_preview_click(vgui_widget* widget, const vgui_event* event, void* user)
{
	(void)widget;
	if (!event || event->type != VGUI_EVENT_CLICK)
		return;
	auto* shell = static_cast<Shell*>(user);
	if (!shell)
		return;
	namespace fs = std::filesystem;
	const fs::path dir = fs::current_path() / "out" / "midi-tune";
	std::error_code ec;
	fs::create_directories(dir, ec);
	// 文件名只用 ASCII：Windows 下窄路径中的 UTF-8 中文会被按本地代码页解释。
	const fs::path wav = dir / ("preview-" +
		std::to_string(shell->midi_tuning.current_family + 1) + ".wav");
	if (music::audio::write_preview_wav(wav, shell->midi_tuning,
		static_cast<music::audio::TimbreFamily>(shell->midi_tuning.current_family)))
	{
		show_notice(*shell, TZ("试听已生成：") + music::library::path_to_utf8(wav), 5000);
	}
	else
	{
		show_notice(*shell, "试听生成失败，请检查 out/midi-tune 目录", 5000);
	}
}

void on_midi_reset_click(vgui_widget* widget, const vgui_event* event, void* user)
{
	(void)widget;
	if (!event || event->type != VGUI_EVENT_CLICK)
		return;
	auto* shell = static_cast<Shell*>(user);
	if (!shell)
		return;
	shell->midi_tuning = music::audio::make_default_tuning();
	apply_midi_tuning(*shell);
	persist_now(*shell);
	shell->pending_content_rebuild = true;
}

// ---- 桌面歌词 ----
// 播放栏「词」按钮与设置页开关共用：同步浮层可见性、按钮配色并落盘。
void style_desktop_lyrics_button(Shell& shell)
{
	if (!shell.desktop_lyrics_button || !shell.desktop_lyrics_icon)
		return;
	const vgui_color bg = shell.desktop_lyrics_on
		? ((kAccent & 0x00FFFFFFu) | 0x33000000u)
		: kTransparent;
	vgui_widget_set_background(shell.desktop_lyrics_button, bg);
	vgui_widget_set_text_color(shell.desktop_lyrics_icon,
		shell.desktop_lyrics_on ? kAccent : kMuted);
}

std::uint32_t& desktop_lyrics_color_ref(Shell& shell, int which)
{
	switch (which)
	{
	case 1: return shell.desktop_lyrics_stroke_color;
	case 2: return shell.desktop_lyrics_base_color;
	case 3: return shell.desktop_lyrics_shadow_color;
	default: return shell.desktop_lyrics_color;
	}
}

void apply_desktop_lyrics_style(Shell& shell)
{
	if (!shell.desktop_lyrics)
		return;
	DesktopLyricsStyle style;
	style.follow_theme = shell.desktop_lyrics_follow_theme;
	style.text_color = shell.desktop_lyrics_color;
	style.stroke_color = shell.desktop_lyrics_stroke_color;
	style.stroke_width = shell.desktop_lyrics_stroke_width;
	style.shadow_color = shell.desktop_lyrics_shadow_color;
	style.shadow_x = shell.desktop_lyrics_shadow_x;
	style.shadow_y = shell.desktop_lyrics_shadow_y;
	style.base_color = shell.desktop_lyrics_base_color;
	shell.desktop_lyrics->set_style(style);
}

void refresh_desktop_lyrics_color_row(DlColorRow& row)
{
	if (!row.shell)
		return;
	const std::uint32_t color =
		desktop_lyrics_color_ref(*row.shell, row.which);
	if (row.swatch)
		vgui_widget_set_background(row.swatch, color);
	if (!row.value)
		return;
	char text[64];
	// 文本底色始终显示透明度；描边色与阴影色只在非全不透明时显示。
	const unsigned alpha = ((color >> 24) & 0xFFu) * 100u / 255u;
	if (row.which == 2 || (row.which != 0 && alpha != 100u))
	{
		std::snprintf(text, sizeof(text), "#%06X · %u%%",
			static_cast<unsigned>(color & 0x00FFFFFFu), alpha);
	}
	else
	{
		std::snprintf(text, sizeof(text), "#%06X",
			static_cast<unsigned>(color & 0x00FFFFFFu));
	}
	vgui_widget_set_text(row.value, text);
}

// 0xAARRGGBB <-> 拾色器的 "#RRGGBB[AA]"（alpha 在最后，255 时省略）。
std::string color_to_picker_hex(std::uint32_t color)
{
	char text[16];
	const unsigned alpha = (color >> 24) & 0xFFu;
	if (alpha == 255)
		std::snprintf(text, sizeof(text), "#%06X",
			static_cast<unsigned>(color & 0x00FFFFFFu));
	else
		std::snprintf(text, sizeof(text), "#%06X%02X",
			static_cast<unsigned>(color & 0x00FFFFFFu), alpha);
	return text;
}

std::uint32_t picker_hex_to_color(const char* hex)
{
	if (!hex)
		return 0;
	std::string_view s(hex);
	if (!s.empty() && s.front() == '#')
		s.remove_prefix(1);
	std::uint32_t value = 0;
	for (const char c : s)
	{
		const int digit = c >= '0' && c <= '9' ? c - '0'
			: c >= 'a' && c <= 'f' ? c - 'a' + 10
			: c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
		if (digit < 0)
			return 0;
		value = (value << 4) | static_cast<std::uint32_t>(digit);
	}
	if (s.size() == 6)
		return 0xFF000000u | value;
	if (s.size() == 8)
		return ((value & 0xFFu) << 24) | (value >> 8);
	return 0;
}

// 拾色器每次拖动都会回调；立即写回 Shell 并驱动浮层重绘。
void on_desktop_lyrics_color_change(void* user, const char* hex)
{
	auto* row = static_cast<DlColorRow*>(user);
	if (!row || !row->shell)
		return;
	auto& color = desktop_lyrics_color_ref(*row->shell, row->which);
	color = picker_hex_to_color(hex);
	// 歌词色只使用 RGB：alpha 由绘制端按层级派生，保持不透明；
	// 描边色、文本底色和阴影色保留拾色器里的透明度。
	if (row->which == 0)
		color |= 0xFF000000u;
	refresh_desktop_lyrics_color_row(*row);
	apply_desktop_lyrics_style(*row->shell);
}

std::string format_desktop_lyrics_px(float value)
{
	char text[32];
	std::snprintf(text, sizeof(text), "%.1f 像素", value);
	return text;
}

// 描边宽度与阴影偏移：拖动即时套用，数值标签同步更新。
void on_desktop_lyrics_stroke_width(vgui_widget* widget, float value,
	void* user)
{
	(void)widget;
	auto* shell = static_cast<Shell*>(user);
	if (!shell)
		return;
	shell->desktop_lyrics_stroke_width = value;
	set_text(shell->desktop_lyrics_stroke_width_label,
		shell->shown_desktop_lyrics_stroke_width, format_desktop_lyrics_px(value));
	apply_desktop_lyrics_style(*shell);
}

void on_desktop_lyrics_shadow_x(vgui_widget* widget, float value, void* user)
{
	(void)widget;
	auto* shell = static_cast<Shell*>(user);
	if (!shell)
		return;
	shell->desktop_lyrics_shadow_x = value;
	set_text(shell->desktop_lyrics_shadow_x_label,
		shell->shown_desktop_lyrics_shadow_x, format_desktop_lyrics_px(value));
	apply_desktop_lyrics_style(*shell);
}

void on_desktop_lyrics_shadow_y(vgui_widget* widget, float value, void* user)
{
	(void)widget;
	auto* shell = static_cast<Shell*>(user);
	if (!shell)
		return;
	shell->desktop_lyrics_shadow_y = value;
	set_text(shell->desktop_lyrics_shadow_y_label,
		shell->shown_desktop_lyrics_shadow_y, format_desktop_lyrics_px(value));
	apply_desktop_lyrics_style(*shell);
}

// 点色块：首次按需创建拾色器，把它作为 context 级弹窗挂在色块下方。
void on_desktop_lyrics_swatch_click(vgui_widget* widget,
	const vgui_event* event, void* user)
{
	auto* row = static_cast<DlColorRow*>(user);
	if (!row || !row->shell || !widget || !event ||
		event->type != VGUI_EVENT_CLICK)
		return;
	Shell& shell = *row->shell;
	if (!row->picker)
	{
		row->picker = vgui_editor_color_picker_create(shell.ui);
		if (!row->picker)
			return;
		vgui_editor_color_picker_set_on_change(row->picker,
			on_desktop_lyrics_color_change, row);
	}
	const std::string hex = color_to_picker_hex(
		desktop_lyrics_color_ref(shell, row->which));
	vgui_editor_color_picker_set_value(row->picker, hex.c_str());
	vgui_editor_color_picker_set_current(row->picker, hex.c_str());
	float x = 0.0f, y = 0.0f, w = 0.0f, h = 0.0f;
	vgui_widget_get_rect(widget, &x, &y, &w, &h);
	vgui_popup_open(shell.ui, vgui_editor_color_picker_widget(row->picker),
		x, y + h + 6.0f);
}

// 恢复默认：跟随主题 + 默认蓝色歌词/描边/阴影参数 + 白色未播放文字。
void on_desktop_lyrics_reset_colors(vgui_widget* widget,
	const vgui_event* event, void* user)
{
	(void)widget;
	if (!event || event->type != VGUI_EVENT_CLICK || !user)
		return;
	auto& shell = *static_cast<Shell*>(user);
	shell.desktop_lyrics_follow_theme = true;
	shell.desktop_lyrics_color = 0xFF4C8DFFu;
	shell.desktop_lyrics_stroke_color = 0xFF7FB8FFu;
	shell.desktop_lyrics_stroke_width = 1.6f;
	shell.desktop_lyrics_shadow_color = 0x9E000000u;
	shell.desktop_lyrics_shadow_x = 1.6f;
	shell.desktop_lyrics_shadow_y = 1.6f;
	shell.desktop_lyrics_base_color = 0xFFFFFFFFu;
	apply_desktop_lyrics_style(shell);
	shell.pending_content_rebuild = true;
	persist_now(shell);
	show_notice(shell, "桌面歌词配色已恢复默认", 2400);
}

void on_desktop_lyrics_follow_theme_value(vgui_widget* widget, float value,
	void* user)
{
	(void)widget;
	auto* shell = static_cast<Shell*>(user);
	if (!shell)
		return;
	shell->desktop_lyrics_follow_theme = value > 0.5f;
	apply_desktop_lyrics_style(*shell);
	// 颜色行在跟随主题时隐藏，切换后整页重建一次即可。
	shell->pending_content_rebuild = true;
	persist_now(*shell);
}

void apply_desktop_lyrics(Shell& shell, bool on)
{
	if (shell.desktop_lyrics_on == on)
		return;
	shell.desktop_lyrics_on = on;
	if (shell.desktop_lyrics)
		shell.desktop_lyrics->set_enabled(on);
	style_desktop_lyrics_button(shell);
	persist_now(shell);
	show_notice(shell, on
		? "桌面歌词已开启 · 锁定后鼠标穿透，点右上角锁图标解锁拖动"
		: "桌面歌词已关闭", 3200);
}

void on_desktop_lyrics_click(vgui_widget* widget, const vgui_event* event,
	void* user)
{
	(void)widget;
	if (!event || event->type != VGUI_EVENT_CLICK || !user)
		return;
	auto& shell = *static_cast<Shell*>(user);
	apply_desktop_lyrics(shell, !shell.desktop_lyrics_on);
}

void on_desktop_lyrics_value(vgui_widget* widget, float value, void* user)
{
	(void)widget;
	auto* shell = static_cast<Shell*>(user);
	if (!shell)
		return;
	apply_desktop_lyrics(*shell, value > 0.5f);
	// 设置页说明文字随开关变化。
	shell->pending_content_rebuild = true;
}

// 一行数值设置：标题 + 滑杆 + 当前值。用于描边宽度和阴影偏移。
vgui_widget* add_desktop_lyrics_slider_row(vgui_widget* card,
	const char* title, float min_value, float max_value, float step,
	float value, vgui_value_fn fn, void* user, std::string* shown,
	vgui_widget** out_label)
{
	add_hairline(card);
	vgui_widget* row = vgui_widget_add(card, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(row, VGUI_LAYOUT_ROW);
	vgui_widget_set_align_items(row, VGUI_ALIGN_CENTER);
	vgui_widget_set_gap(row, 12.0f);
	vgui_widget_set_size(row, 0.0f, 34.0f);
	make_flat(row);
	add_label(row, title, 13.0f, kText);
	vgui_widget* slider = vgui_widget_add(row, VGUI_SLIDER, nullptr);
	vgui_widget_set_grow(slider, 1.0f);
	vgui_widget_set_range(slider, min_value, max_value);
	vgui_widget_set_step(slider, step);
	vgui_widget_set_value(slider, value);
	vgui_widget_set_accent(slider, kAccent);
	vgui_widget_on_value(slider, fn, user);
	*shown = format_desktop_lyrics_px(value);
	vgui_widget* value_label = add_value_label(row, shown, 72.0f);
	if (out_label)
		*out_label = value_label;
	return slider;
}

// 一行颜色设置：标题 + 可点击色块 + 十六进制值。点击色块弹出 vgui 自带
// 拾色器；颜色变化即时写回 Shell 并驱动浮层重绘。描边色、文本底色和
// 阴影色的 alpha 可调，歌词色只使用 RGB。
vgui_widget* add_desktop_lyrics_color_row(vgui_widget* card, Shell& shell,
	int which, const char* title)
{
	add_hairline(card);

	auto row = std::make_unique<DlColorRow>();
	row->shell = &shell;
	row->which = which;
	DlColorRow* row_ptr = row.get();
	shell.desktop_lyrics_color_rows.push_back(std::move(row));

	vgui_widget* box = vgui_widget_add(card, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(box, VGUI_LAYOUT_COLUMN);
	vgui_widget_set_align_items(box, VGUI_ALIGN_STRETCH);
	vgui_widget_set_gap(box, 3.0f);
	vgui_widget_set_margin(box, 0.0f, 8.0f, 0.0f, 2.0f);
	make_flat(box);

	vgui_widget* header = vgui_widget_add(box, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(header, VGUI_LAYOUT_ROW);
	vgui_widget_set_align_items(header, VGUI_ALIGN_CENTER);
	vgui_widget_set_justify(header, VGUI_JUSTIFY_SPACE_BETWEEN);
	vgui_widget_set_size(header, 0.0f, 44.0f);
	make_flat(header);
	add_label(header, title, 13.0f, kText);

	vgui_widget* right = vgui_widget_add(header, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(right, VGUI_LAYOUT_ROW);
	vgui_widget_set_align_items(right, VGUI_ALIGN_CENTER);
	vgui_widget_set_gap(right, 8.0f);
	vgui_widget_set_size(right, 0.0f, 32.0f);
	make_flat(right);
	row_ptr->swatch = vgui_widget_add(right, VGUI_PANEL, nullptr);
	vgui_widget_set_size(row_ptr->swatch, 72.0f, 22.0f);
	vgui_widget_set_rounding(row_ptr->swatch, 6.0f);
	vgui_widget_set_border(row_ptr->swatch, kBorder, 1.0f);
	vgui_widget_on_event(row_ptr->swatch, on_desktop_lyrics_swatch_click,
		row_ptr);
	row_ptr->value = add_label(right, "", 12.0f, kMuted);
	vgui_widget_set_size(row_ptr->value, 120.0f, 0.0f);
	vgui_widget_set_text_align(row_ptr->value, 1.0f, 0.5f);

	add_label(box, which == 2
		? "未播放的歌词文字颜色（可调透明度）；进度经过后改用歌词颜色"
		: which == 3
			? "文字阴影颜色；把透明度调到 0% 即可关闭阴影"
			: "点击色块打开拾色器，拖动即时生效", 12.0f, kMuted);

	refresh_desktop_lyrics_color_row(*row_ptr);
	return box;
}

// 扫描结果页：最近一次扫描的概要统计 + 按「新增 / 更新 / 移除 / 缺失」
// 分组的曲目明细。报告来自 LibraryService::last_scan_report()，会话内有效，
// 不持久化——刚启动时显示引导文案。明细行都带格式与完整路径。
// 设置页「ReplayGain」开关：切换即对当前曲目生效并持久化。
int hotkey_vk_from_key(int key)
{
	if (key >= 'a' && key <= 'z')
		return key - 'a' + 'A';
	if (key >= 'A' && key <= 'Z')
		return key;
	if (key >= '0' && key <= '9')
		return key;
	if (key == ' ')
		return 0x20;
	if (key == VGUI_KEY_ENTER)
		return 0x0D;
	if (key == VGUI_KEY_LEFT)
		return 0x25;
	if (key == VGUI_KEY_UP)
		return 0x26;
	if (key == VGUI_KEY_RIGHT)
		return 0x27;
	if (key == VGUI_KEY_DOWN)
		return 0x28;
	if (key >= VGUI_KEY_F1 && key <= VGUI_KEY_F12)
		return 0x70 + (key - VGUI_KEY_F1);
	return 0;
}

std::string hotkey_chord_text(const music::playback::HotkeyChord& chord)
{
	std::string text;
	auto add_part = [&text](const char* part) {
		if (!text.empty())
			text += "+";
		text += part;
	};
	if (chord.mods & 2)
		add_part("Ctrl");
	if (chord.mods & 1)
		add_part("Alt");
	if (chord.mods & 4)
		add_part("Shift");
	if (chord.mods & 8)
		add_part("Win");
	const int vk = chord.vk;
	if (vk == 0x20)
		add_part("Space");
	else if (vk == 0x25)
		add_part("←");
	else if (vk == 0x26)
		add_part("↑");
	else if (vk == 0x27)
		add_part("→");
	else if (vk == 0x28)
		add_part("↓");
	else if (vk == 0x0D)
		add_part("Enter");
	else if (vk >= 0x70 && vk <= 0x7B)
		add_part(("F" + std::to_string(vk - 0x70 + 1)).c_str());
	else if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9'))
		add_part(std::string(1, static_cast<char>(vk)).c_str());
	else
		add_part(("VK" + std::to_string(vk)).c_str());
	return text;
}

void on_hotkey_capture_click(vgui_widget* widget, const vgui_event* event, void* user)
{
	(void)widget;
	if (!event || event->type != VGUI_EVENT_CLICK || !user)
		return;
	auto* target = static_cast<HotkeyTarget*>(user);
	if (!target || !target->shell)
		return;
	Shell& shell = *target->shell;
	shell.hotkey_capture_action = target->action;
	if (shell.ui)
		vgui_set_focus(shell.ui, nullptr);
	if (widget)
		vgui_widget_set_text(widget, TZ("按下组合键…"));
	show_notice(shell, TZ("按下新的组合键（Esc 取消）"), 2500);
}

std::string output_device_label(Shell& shell)
{
	if (!shell.audio)
		return TZ("系统默认");
	const unsigned int desired = shell.audio->desired_output_device();
	if (desired == music::audio::kDefaultOutputDevice)
		return TZ("系统默认");
	for (const auto& dev : music::audio::enumerate_playback_devices())
	{
		if (dev.id == desired)
			return dev.name;
	}
	return TZ("系统默认");
}

// 循环切换输出设备（含「系统默认」伪项）；切换经引擎热插拔同一路径重建，
// 当前曲目与位置保持（淡化会被取消，与热插拔语义一致）。
void on_output_device_click(vgui_widget* widget, const vgui_event* event, void* user)
{
	(void)widget;
	if (!event || event->type != VGUI_EVENT_CLICK || !user)
		return;
	auto* shell = static_cast<Shell*>(user);
	if (!shell->audio)
		return;
	std::vector<music::audio::OutputDeviceInfo> devices;
	devices.push_back(music::audio::OutputDeviceInfo{ music::audio::kDefaultOutputDevice, std::string(TZ("系统默认")) });
	for (auto& dev : music::audio::enumerate_playback_devices())
		devices.push_back(dev);
	const unsigned int current = shell->audio->desired_output_device();
	std::size_t index = 0;
	for (std::size_t i = 0; i < devices.size(); ++i)
	{
		if (devices[i].id == current)
		{
			index = i;
			break;
		}
	}
	const auto& next = devices[(index + 1) % devices.size()];
	shell->audio->set_output_device(next.id);
	shell->store.set_output_device_name(
		next.id == music::audio::kDefaultOutputDevice ? std::string() : next.name);
	persist_now(*shell);
	show_notice(*shell, TZ("已切换输出设备：") + next.name, 2500);
	shell->pending_content_rebuild = true;
}

void on_minimize_to_tray_value(vgui_widget* widget, float value, void* user)
{
	(void)widget;
	auto* shell = static_cast<Shell*>(user);
	if (!shell)
		return;
	shell->minimize_to_tray = value > 0.5f;
	shell->store.set_minimize_to_tray(shell->minimize_to_tray);
	persist_now(*shell);
	show_notice(*shell, shell->minimize_to_tray
		? "最小化到托盘：开" : "最小化到托盘：关", 2000);
}

void on_rg_enabled_value(vgui_widget* widget, float value, void* user)
{
	(void)widget;
	auto* shell = static_cast<Shell*>(user);
	if (!shell)
		return;
	shell->rg_enabled = value > 0.5f;
	shell->store.set_rg_enabled(shell->rg_enabled);
	shell->store.save();
	// 立即应用：当前引擎在播曲目（交叉淡化转正后 advance_path 优先）。
	float gain = 0.0f;
	if (shell->rg_enabled && shell->audio)
	{
		const auto snap = shell->audio->snapshot();
		const std::string& path = !snap.advance_path.empty()
			? snap.advance_path
			: (shell->queue.current_index() < shell->queue.tracks().size()
				? shell->queue.tracks()[shell->queue.current_index()].path
				: std::string{});
		if (const auto* t = shell->library.find_by_path(path))
			gain = t->rg_track_gain;
	}
	if (shell->audio)
		shell->audio->set_track_gain(gain);
	show_notice(*shell, shell->rg_enabled ? "响度归一已开启"
		: "响度归一已关闭", 2000);
}

// 设置页「扫描包含子文件夹」开关：切换后立即重扫，扫描结果页会直接展示
// 两种模式的差异（仅顶层时子目录曲目按「移除」处理，重新开启即恢复）。
void on_scan_recursive_value(vgui_widget* widget, float value, void* user)
{
	(void)widget;
	auto* shell = static_cast<Shell*>(user);
	if (!shell)
		return;
	const bool on = value > 0.5f;
	shell->library.set_scan_recursive(on);
	// 空闲时立即落盘；扫描进行中交给补扫落盘，避免主线程等后台写盘。
	if (!shell->library.scan_in_progress())
		shell->library.save();
	show_notice(*shell, on ? "已开启递归扫描，正在重新扫描…"
		: "已改为仅扫描顶层目录，正在重新扫描…", 3000);
	shell->library.scan_async();
}

// ---- 曲库目录管理（设置页「曲库」卡片）----
// 每个扫描目录一行「移除」按钮；按钮 user 携带目录路径，点完即释放。
struct FolderRemoveTarget
{
	Shell* shell;
	std::string path;
};

// ---- 睡眠定时 / 减少动画 的设置页回调 ----
struct SleepMinutesTarget { Shell* shell; int minutes; };

void on_sleep_minutes_click(vgui_widget* widget, const vgui_event* event, void* user)
{
	(void)widget;
	if (!event || event->type != VGUI_EVENT_CLICK)
		return;
	auto* target = static_cast<SleepMinutesTarget*>(user);
	if (!target || !target->shell)
	{
		delete target;
		return;
	}
	Shell& shell = *target->shell;
	const int minutes = target->minutes;
	delete target;
	arm_sleep_timer(shell, minutes);
}

void on_sleep_timer_value(vgui_widget* widget, float value, void* user)
{
	(void)widget;
	auto* shell = static_cast<Shell*>(user);
	if (!shell)
		return;
	if (value > 0.5f)
	{
		arm_sleep_timer(*shell, shell->sleep_minutes);
	}
	else
	{
		shell->sleep_timer_on = false;
		show_notice(*shell, "睡眠定时已关闭", 2000);
	}
}

// 开机启动：HKCU Run 下的 "music" 值，指向当前 exe（带引号）。读失败视为关闭。
bool autostart_is_enabled()
{
	HKEY key = nullptr;
	if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", 0, KEY_READ, &key) != ERROR_SUCCESS)
		return false;
	wchar_t buf[1024] = {};
	DWORD type = 0, bytes = sizeof(buf);
	const bool ok = RegQueryValueExW(key, L"music", nullptr, &type, reinterpret_cast<BYTE*>(buf), &bytes) == ERROR_SUCCESS;
	RegCloseKey(key);
	return ok;
}

bool set_autostart(bool on)
{
	HKEY key = nullptr;
	if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", 0, KEY_SET_VALUE, &key) != ERROR_SUCCESS)
		return false;
	LONG rc;
	if (on)
	{
		wchar_t exe[1024] = {};
		const DWORD n = GetModuleFileNameW(nullptr, exe, 1024);
		std::wstring value = L"\"";
		value.append(exe, n);
		value += L"\"";
		rc = RegSetValueExW(key, L"music", 0, REG_SZ, reinterpret_cast<const BYTE*>(value.c_str()), static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t)));
	}
	else
	{
		rc = RegDeleteValueW(key, L"music");
	}
	RegCloseKey(key);
	return rc == ERROR_SUCCESS || (!on && rc == ERROR_FILE_NOT_FOUND);
}

void on_autostart_value(vgui_widget* widget, float value, void* user)
{
	(void)widget;
	auto* shell = static_cast<Shell*>(user);
	if (!shell)
		return;
	const bool on = value > 0.5f;
	if (!set_autostart(on))
	{
		show_notice(*shell, TZ("开机启动设置失败"), 3000);
		shell->pending_content_rebuild = true;
		return;
	}
	show_notice(*shell, on ? "已开启开机启动" : "已关闭开机启动", 2000);
}

void on_file_assoc_value(vgui_widget* widget, float value, void* user)
{
	(void)widget;
	auto* shell = static_cast<Shell*>(user);
	if (!shell)
		return;
	const bool on = value > 0.5f;
	if (!music::ui::set_file_association(on))
	{
		show_notice(*shell, TZ("音频文件关联设置失败"), 3000);
		shell->pending_content_rebuild = true;
		return;
	}
	show_notice(*shell, on ? "已关联音频文件，双击即可用本播放器打开" : "已取消音频文件关联", 2500);
	app_log("INFO", on ? "file association enabled" : "file association disabled");
}

void on_spectrum_centered_value(vgui_widget* widget, float value, void* user)
{
	(void)widget;
	auto* shell = static_cast<Shell*>(user);
	if (!shell)
		return;
	shell->spectrum_centered = value > 0.5f;
	shell->store.set_spectrum_centered(shell->spectrum_centered);
	shell->store.save();
	show_notice(*shell, shell->spectrum_centered ? "频谱样式：中央对称"
		: "频谱样式：线性", 2000);
}

void on_spectrum_flow_value(vgui_widget* widget, float value, void* user)
{
	(void)widget;
	auto* shell = static_cast<Shell*>(user);
	if (!shell)
		return;
	shell->spectrum_flow = value > 0.5f;
	shell->store.set_spectrum_flow(shell->spectrum_flow);
	shell->store.save();
	show_notice(*shell, shell->spectrum_flow ? "频谱配色：流光变换"
		: "频谱配色：主题渐变", 2000);
}

void on_gpu_prefer_low_power_value(vgui_widget* widget, float value, void* user)
{
	(void)widget;
	auto* shell = static_cast<Shell*>(user);
	if (!shell)
		return;
	const bool before = shell->store.gpu_prefer_low_power();
	const bool on = value > 0.5f;
	if (before == on)
		return;
	shell->store.set_gpu_prefer_low_power(on);
	if (!shell->persist_enabled || !shell->store.save())
	{
		shell->store.set_gpu_prefer_low_power(before);
		shell->pending_content_rebuild = true;
		show_notice(*shell, "未能确认保存，显卡设置已复原", 3000);
		return;
	}
	shell->gpu_prefer_low_power = on;
	show_notice(*shell, on ? "已设为优先使用集成显卡，重启后生效"
		: "已设为优先使用独立显卡，重启后生效", 3000);
}

void on_reduce_animations_value(vgui_widget* widget, float value, void* user)
{
	(void)widget;
	auto* shell = static_cast<Shell*>(user);
	if (!shell)
		return;
	shell->reduce_animations = value > 0.5f;
	apply_animation_speed(*shell);
	// 外观偏好随 playback.json 持久化，重启后保持。
	shell->store.set_reduce_animations(shell->reduce_animations);
	shell->store.save();
	show_notice(*shell, shell->reduce_animations ? "已减少动画" : "动画已恢复",
		2000);
}

void on_gpu_single_frame_trial_value(vgui_widget*, float value, void* user)
{
	auto& shell = *static_cast<Shell*>(user);
	const bool before = shell.store.gpu_single_frame_trial();
	const bool on = value > 0.5f;
	if (before == on)
		return;
	if (on && shell.gpu_frame_trial_status == GpuFrameTrialStatus::Unavailable)
		return;
	shell.store.set_gpu_single_frame_trial(on);
	if (!shell.persist_enabled || !shell.store.save())
	{
		shell.store.set_gpu_single_frame_trial(before);
		shell.pending_content_rebuild = true;
		show_notice(shell, "未能确认保存，试用开关已复原", 3000);
		return;
	}
	if (shell.gpu_frame_trial_status == GpuFrameTrialStatus::Unavailable)
		shell.pending_content_rebuild = true;
	show_notice(shell, on ? "已保存 1 帧试用，重启后生效"
		: "已关闭 1 帧试用，重启后使用默认设置", 2400);
}

void on_remove_folder_click(vgui_widget* widget, const vgui_event* event, void* user)
{
	(void)widget;
	if (!event || event->type != VGUI_EVENT_CLICK)
		return;
	auto* target = static_cast<FolderRemoveTarget*>(user);
	if (!target || !target->shell)
	{
		delete target;
		return;
	}
	Shell& shell = *target->shell;
	const std::string path = target->path;
	delete target;
	shell.library.remove_folder(path);
	// 移除目录下的曲目由下一次扫描按「已移除」清掉（removed_prefixes_），
	// 这里立即补扫让结果页直接展示差异。
	show_notice(shell, "已移除目录，正在重新扫描…", 2500);
	shell.library.scan_async();
}

bool copy_data_file(const std::filesystem::path& src, const std::filesystem::path& dst)
{
	std::error_code ec;
	if (!std::filesystem::is_regular_file(src, ec))
		return false;
	std::filesystem::copy_file(src, dst, std::filesystem::copy_options::overwrite_existing, ec);
	return !ec;
}

// 清空曲库确认框回调（vgui 不负责释放回调 user，Shell 由宿主持有）。
// 1=确认清空：逐个移除扫描目录，曲目由补扫统一按「已移除」清理。
void on_library_dialog(vgui_context*, int result, const char* text, void* user)
{
	(void)text;
	auto* shell = static_cast<Shell*>(user);
	if (!shell)
		return;
	const int action = std::exchange(shell->library_dialog_action, 0);
	if (result != VGUI_MODAL_RESULT_CONFIRM)
		return;
	if (action == 1)
	{
		const std::vector<std::string> folders = shell->library.folders();
		for (const auto& f : folders)
			shell->library.remove_folder(f);
		show_notice(*shell, "已清空曲库，正在重新扫描…", 3000);
		shell->library.scan_async();
		return;
	}
	if (action == 2)
	{
		const std::string dir = std::exchange(shell->pending_import_dir, std::string());
		if (dir.empty() || shell->library.scan_in_progress())
		{
			if (!dir.empty())
				show_notice(*shell, "请等扫描完成后再导入备份", 3000);
			return;
		}
		if (shell->audio)
			shell->audio->stop();
		const std::filesystem::path base = music::library::path_from_utf8(dir);
		bool copied = false;
		if (copy_data_file(base / "library.json", shell->library.storage_path()))
			copied = true;
		if (copy_data_file(base / "playback.json", shell->store.storage_path()))
			copied = true;
		if (!copied)
		{
			show_notice(*shell, "导入失败：备份文件不可读", 4000);
			app_log("ERROR", "data backup import failed, unreadable backup in " + dir);
			return;
		}
		shell->library.load();
		shell->store.load();
		// 播放现场与 EQ/淡化/MIDI 设置按启动流程重新应用；主题等外观在下次建窗前读取，本次不换。
		restore_session(*shell);
		shell->eq = shell->store.eq();
		shell->crossfade = shell->store.crossfade();
		shell->midi_tuning = shell->store.midi_tuning();
		if (shell->audio)
		{
			shell->audio->set_equalizer(shell->eq);
			shell->audio->set_crossfade(shell->crossfade.enabled, shell->crossfade.seconds);
			shell->audio->set_midi_config(shell->store.midi_config());
		}
		app_log("INFO", "data backup imported from " + dir);
		show_notice(*shell, "已导入备份（主题等外观设置重启后生效）", 3500);
		shell->pending_ui_rebuild = true;
	}
}

void confirm_clear_library(Shell& shell)
{
	if (!shell.ui)
		return;
	if (shell.library.folders().empty())
	{
		show_notice(shell, "曲库还没有扫描目录", 1800);
		return;
	}
	shell.library_dialog_action = 1;
	const std::string msg = TZ("确定清空曲库？将移除全部 ") +
		std::to_string(shell.library.folders().size()) + TZ(" 个扫描目录与 ") +
		std::to_string(shell.library.tracks().size()) +
		" 首曲目（磁盘上的音乐文件不受影响，重新扫描即可恢复）。";
	vgui_dialog_confirm(shell.ui, "清空曲库", msg.c_str(), 1,
		on_library_dialog, &shell);
}

void on_clear_library_click(vgui_widget* widget, const vgui_event* event, void* user)
{
	(void)widget;
	if (!event || event->type != VGUI_EVENT_CLICK)
		return;
	confirm_clear_library(*static_cast<Shell*>(user));
}

void on_duplicates_close(vgui_widget* widget, const vgui_event* event, void* user)
{
	(void)widget;
	if (!event || event->type != VGUI_EVENT_CLICK || !user)
		return;
	vgui_modal_close(static_cast<Shell*>(user)->ui, VGUI_MODAL_RESULT_CANCEL);
}

void on_duplicates_click(vgui_widget* widget, const vgui_event* event, void* user)
{
	(void)widget;
	if (!event || event->type != VGUI_EVENT_CLICK || !user)
		return;
	auto& shell = *static_cast<Shell*>(user);
	if (!shell.ui || vgui_modal_active(shell.ui))
		return;
	const auto groups = shell.library.duplicate_groups();
	vgui_widget* panel = vgui_widget_create(shell.ui, VGUI_PANEL, nullptr);
	if (!panel)
		return;
	vgui_widget_set_id(panel, "music.duplicates.dialog");
	vgui_widget_set_layout(panel, VGUI_LAYOUT_COLUMN);
	vgui_widget_set_align_items(panel, VGUI_ALIGN_STRETCH);
	vgui_widget_set_size(panel, 640.0f, 520.0f);
	vgui_widget_set_padding(panel, 18.0f, 14.0f, 18.0f, 14.0f);
	vgui_widget_set_gap(panel, 8.0f);
	vgui_widget_set_background(panel, kCard);
	vgui_widget_set_rounding(panel, kRadiusCard);
	vgui_widget_set_border(panel, kBorder, 1.0f);
	vgui_widget* title = add_label(panel, "疑似重复曲目", 18.0f, kText);
	vgui_widget_set_font_weight(title, VGUI_FONT_WEIGHT_SEMI_BOLD);
	add_label(panel, "标题、艺术家与时长相同的曲目成组列出；本对话框只作查看", 12.0f, kMuted);
	vgui_widget* scroll = vgui_widget_add(panel, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(scroll, VGUI_LAYOUT_COLUMN);
	vgui_widget_set_align_items(scroll, VGUI_ALIGN_STRETCH);
	vgui_widget_set_grow(scroll, 1.0f);
	vgui_widget_set_gap(scroll, 4.0f);
	vgui_panel_set_scrollable(scroll, 0, 1);
	make_flat(scroll);
	if (groups.empty())
	{
		add_label(scroll, "没有发现疑似重复曲目", 13.0f, kMuted);
	}
	else
	{
		const std::size_t shown_groups = std::min<std::size_t>(groups.size(), 30);
		for (std::size_t gi = 0; gi < shown_groups; ++gi)
		{
			const auto& group = groups[gi].tracks;
			const auto* head = group.front();
			std::string head_text = head->title;
			if (!head->artist.empty())
				head_text += " — " + head->artist;
			head_text += "（" + std::to_string(group.size()) + TZ(" 首）");
			vgui_widget* head_label = add_label(scroll, head_text.c_str(), 13.0f, kText);
			vgui_widget_set_font_weight(head_label, VGUI_FONT_WEIGHT_SEMI_BOLD);
			const std::size_t shown_tracks = std::min<std::size_t>(group.size(), 6);
			for (std::size_t ti = 0; ti < shown_tracks; ++ti)
			{
				vgui_widget* path_label = add_label(scroll, group[ti]->path.c_str(), 12.0f, kMuted);
				vgui_widget_set_max_size(path_label, 560.0f, 0.0f);
			}
			if (group.size() > shown_tracks)
				add_label(scroll, (TZ("…还有 ") + std::to_string(group.size() - shown_tracks) + TZ(" 首")).c_str(), 12.0f, kMuted);
		}
		if (groups.size() > shown_groups)
			add_label(scroll, (TZ("仅显示前 30 组（共 ") + std::to_string(groups.size()) + TZ(" 组）")).c_str(), 12.0f, kMuted);
	}
	vgui_widget* footer = vgui_widget_add(panel, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(footer, VGUI_LAYOUT_ROW);
	vgui_widget_set_justify(footer, VGUI_JUSTIFY_END);
	vgui_widget_set_align_items(footer, VGUI_ALIGN_CENTER);
	vgui_widget_set_size(footer, 0.0f, 44.0f);
	make_flat(footer);
	add_outlined_button(footer, "关闭", on_duplicates_close, &shell);
	vgui_modal_options options;
	vgui_modal_options_default(&options);
	options.close_on_escape = 1;
	options.close_on_backdrop = 1;
	options.dim_background = 1;
	options.destroy_on_close = 1;
	options.escape_result = VGUI_MODAL_RESULT_CANCEL;
	options.backdrop_result = VGUI_MODAL_RESULT_CANCEL;
	if (vgui_modal_show(shell.ui, panel, &options))
		vgui_modal_set_drag_handle(shell.ui, panel);
}

void on_backup_export_click(vgui_widget* widget, const vgui_event* event, void* user)
{
	(void)widget;
	if (!event || event->type != VGUI_EVENT_CLICK || !user)
		return;
	auto* shell = static_cast<Shell*>(user);
	vgui::file_dialog_options options;
	options.title = "选择备份导出目录";
	options.accept_label = "导出到此文件夹";
	options.cancel_label = "取消";
	Shell* target = shell;
	const bool shown = vgui::select_folder(options,
		[target](const vgui::file_dialog_result& result)
		{
			if (result.failed())
			{
				show_notice(*target, TZ("打开文件夹失败：") + result.error, 4000);
				return;
			}
			if (!result.ok() || result.paths.empty())
				return;
			const std::filesystem::path dir = music::library::path_from_utf8(result.paths[0]);
			int copied = 0;
			if (copy_data_file(target->library.storage_path(), dir / "library.json"))
				++copied;
			if (copy_data_file(target->store.storage_path(), dir / "playback.json"))
				++copied;
			{
				std::ofstream info(dir / "backup-info.txt");
				info << "music data backup (library.json + playback.json)\n";
				info << "note: covers/ and pcm-cache/ are not included; rescanning rebuilds them.\n";
			}
			if (copied == 0)
			{
				show_notice(*target, "导出失败：找不到数据文件", 4000);
				app_log("ERROR", "data backup export failed: no data files copied");
				return;
			}
			app_log("INFO", "data backup exported to " + result.paths[0]);
			show_notice(*target, TZ("已导出备份：") + result.paths[0] +
				TZ("（") + std::to_string(copied) + TZ(" 个文件）"), 3500);
		});
	if (!shown)
		show_notice(*shell, "系统文件夹对话框不可用", 4000);
}

void on_backup_import_click(vgui_widget* widget, const vgui_event* event, void* user)
{
	(void)widget;
	if (!event || event->type != VGUI_EVENT_CLICK || !user)
		return;
	auto* shell = static_cast<Shell*>(user);
	if (shell->library.scan_in_progress())
	{
		show_notice(*shell, "请等扫描完成后再导入备份", 3000);
		return;
	}
	vgui::file_dialog_options options;
	options.title = "选择备份目录";
	options.accept_label = "从此文件夹导入";
	options.cancel_label = "取消";
	Shell* target = shell;
	const bool shown = vgui::select_folder(options,
		[target](const vgui::file_dialog_result& result)
		{
			if (result.failed())
			{
				show_notice(*target, TZ("打开文件夹失败：") + result.error, 4000);
				return;
			}
			if (!result.ok() || result.paths.empty())
				return;
			const std::filesystem::path dir = music::library::path_from_utf8(result.paths[0]);
			std::error_code ec;
			const bool has_library = std::filesystem::exists(dir / "library.json", ec);
			const bool has_playback = std::filesystem::exists(dir / "playback.json", ec);
			if (!has_library && !has_playback)
			{
				show_notice(*target, "该文件夹没有 library.json / playback.json，无法导入", 4000);
				return;
			}
			target->pending_import_dir = result.paths[0];
			target->library_dialog_action = 2;
			const std::string msg = TZ("确定导入此备份？将覆盖当前曲库与播放数据（歌单/历史/队列）：") +
				result.paths[0];
			vgui_dialog_confirm(target->ui, "导入备份", msg.c_str(), 1,
				on_library_dialog, target);
		});
	if (!shown)
		show_notice(*shell, "系统文件夹对话框不可用", 4000);
}

void on_retry_scan_click(vgui_widget*, const vgui_event* event, void* user)
{
	if (!event || event->type != VGUI_EVENT_CLICK)
		return;
	auto& shell = *static_cast<Shell*>(user);
	if (shell.library.scan_in_progress())
	{
		show_notice(shell, "正在扫描，请稍候…");
		return;
	}
	show_notice(shell, "正在重新扫描…");
	shell.library.scan_async();
}

void build_scan_results(Shell& shell)
{
	vgui_widget* c = shell.content;
	add_label(c, "扫描结果", 24.0f, kText);
	add_label(c, "扫描明细仅在当前会话中保留。", 13.0f, kMuted);

	using Persistence = music::library::ScanReport::Persistence;
	const music::library::ScanReport& report = shell.library.last_scan_report();
	const music::library::ScanStats& stats = report.stats;
	if (report.persistence == Persistence::NotRun)
	{
		add_label(c, "本会话还没有扫描记录。点顶栏「扫描曲库」选择音乐文件夹，"
			"支持一次选中多个文件夹。", 14.0f, kMuted);
		return;
	}

	// ---- 概要卡片 ----
	vgui_widget* card = add_section_card(c, "本次扫描");
	if (report.persistence == Persistence::Failed)
	{
		add_label(card, "本次扫描未能写入曲库文件。",
			14.0f, pick(kMissing, 0xFF875819));
		add_outlined_button(card, "重试扫描", on_retry_scan_click, &shell);
	}
	else
		add_label(card, "本次扫描已保存到曲库。", 13.0f, kMuted);
	const std::string summary = TZ("新增 ") + std::to_string(stats.added) +
		TZ(" · 更新 ") + std::to_string(stats.updated) +
		TZ(" · 移除 ") + std::to_string(stats.removed) +
		TZ(" · 未变化 ") + std::to_string(stats.unchanged);
	add_label(card, summary.c_str(), 14.0f, kText);
	const std::string elapsed = stats.elapsed_ms < 1000.0
		? std::to_string(static_cast<int>(stats.elapsed_ms)) + TZ(" 毫秒")
		: std::to_string(stats.elapsed_ms / 1000.0).substr(0, 4) + TZ(" 秒");
	add_label(card, (TZ("耗时 ") + elapsed + TZ(" · 当前配置 ") +
		std::to_string(shell.library.folders().size()) + TZ(" 个目录")).c_str(),
		12.0f, kMuted);

	// 曲库格式分布：按 Track.format（".mp3" 之类）聚合计数。
	std::vector<std::pair<std::string, std::size_t>> fmt_counts;
	for (const auto& t : shell.library.tracks())
	{
		std::string fmt = format_label(t.format);
		if (fmt.empty())
			fmt = "未知";
		bool found = false;
		for (auto& kv : fmt_counts)
			if (kv.first == fmt) { ++kv.second; found = true; break; }
		if (!found)
			fmt_counts.emplace_back(std::move(fmt), 1);
	}
	if (!fmt_counts.empty())
	{
		std::string dist = "曲库格式：";
		bool first_kind = true;
		for (const auto& kv : fmt_counts)
		{
			if (!first_kind)
				dist += " · ";
			first_kind = false;
			dist += kv.first + " " + std::to_string(kv.second);
		}
		add_label(card, dist.c_str(), 12.0f, kMuted);
	}

	// ---- 分类明细列表（分组行不可选，明细行 tooltip 挂完整路径）----
	vgui_widget* list = vgui_widget_add(c, VGUI_LIST, nullptr);
	vgui_widget_set_size(list, 0.0f, 0.0f);
	vgui_widget_set_grow(list, 1.0f);
	vgui_list_set_empty_text(list, "本次扫描没有变化，所有曲目已复用");

	auto add_report_group = [&](const char* title,
		const std::vector<music::library::Track>& rows, std::size_t truncated,
		bool alert)
	{
		if (rows.empty() && truncated == 0)
			return;
		add_song_group(list, title, rows.size() + truncated);
		for (const auto& t : rows)
		{
			std::string main_text = std::string(title) + "　" + t.title;
			const vgui_item_id item = vgui_list_add_item(
				list, main_text.c_str(), nullptr);
			std::string detail = format_label(t.format);
			if (!detail.empty())
				detail += " · ";
			detail += t.path;
			vgui_list_set_item_detail(list, item, detail.c_str());
			if (alert)
				vgui_list_set_item_text_color(list, item, kMissing);
			vgui_list_set_item_tooltip(list, item, t.path.c_str());
		}
		if (truncated > 0)
		{
			const std::string more =
				TZ("… 还有 ") + std::to_string(truncated) + TZ(" 首未列出");
			const vgui_item_id item = vgui_list_add_item(list, more.c_str(), nullptr);
			vgui_list_set_item_detail(list, item, "");
			vgui_list_set_item_text_color(list, item, kMuted);
		}
	};
	add_report_group("新增", report.added, report.added_truncated, false);
	add_report_group("更新", report.updated, report.updated_truncated, false);
	add_report_group("移除", report.removed, report.removed_truncated, true);
	add_report_group("缺失", report.missing, report.missing_truncated, true);
}

void build_settings(Shell& shell)
{
	// 设置页本身不画封面，先结算一次缓存再显示数字，页面上的张数才和实际一致
	// （其它页面要等建完才知道哪些纹理本轮用得上，只能在收尾时回收）。
	trim_cover_textures(shell);

	vgui_widget* c = shell.content;
	add_label(c, "设置", 24.0f, kText);
	add_label(c, "均衡器与交叉淡化即时生效。", 13.0f, kMuted);

	// 卡片放进可纵向滚动的内层面板：加入均衡器后设置页远超一屏，
	// 固定布局会直接截掉底部卡片。
	vgui_widget* page = vgui_widget_add(c, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(page, VGUI_LAYOUT_COLUMN);
	vgui_widget_set_align_items(page, VGUI_ALIGN_STRETCH);
	vgui_widget_set_grow(page, 1.0f);
	vgui_widget_set_gap(page, 16.0f);
	vgui_widget_set_background(page, kTransparent);
	vgui_panel_set_scrollable(page, 0, 1);
	shell.settings_scroll = page;
	c = page;

	// 曲库：让用户直观看到持久化是否生效（数量、目录、数据文件位置）。
	vgui_widget* lib = add_section_card(c, "曲库");
	const std::string summary = TZ("已入库 ") +
		std::to_string(shell.library.tracks().size()) + TZ(" 首 · ") +
		std::to_string(shell.library.folders().size()) + TZ(" 个目录");
	add_label(lib, summary.c_str(), 14.0f, kText);
	const std::string path = TZ("数据文件：") +
		music::library::path_to_utf8(shell.library.storage_path());
	vgui_widget* path_label = add_label(lib, path.c_str(), 12.0f, kMuted);
	vgui_widget_set_max_size(path_label, 620.0f, 0.0f);

	// 扫描目录列表：逐个可移除（连带清理其曲目），配合「清空曲库」。
	if (!shell.library.folders().empty())
	{
		add_label(lib, "扫描目录", 13.0f, kText);
		for (const auto& folder : shell.library.folders())
		{
			vgui_widget* row = vgui_widget_add(lib, VGUI_PANEL, nullptr);
			vgui_widget_set_layout(row, VGUI_LAYOUT_ROW);
			vgui_widget_set_align_items(row, VGUI_ALIGN_CENTER);
			vgui_widget_set_size(row, 0.0f, 44.0f);
			vgui_widget_set_gap(row, 10.0f);
			make_flat(row);
			vgui_widget* name = add_label(row, folder.c_str(), 12.0f, kMuted);
			vgui_widget_set_grow(name, 1.0f);
			vgui_widget_set_max_size(name, 520.0f, 0.0f);
			add_outlined_button(row, "移除", on_remove_folder_click,
				new FolderRemoveTarget{ &shell, folder });
		}
		add_outlined_button(lib, "清空曲库", on_clear_library_click, &shell);
	}
	add_label(lib, "最近一次扫描的保存状态见「扫描结果」。", 12.0f, kMuted);
	// 扫描深度：递归（默认）或仅顶层。切换即重扫，结果页看差异。
	add_switch_row(lib, "扫描包含子文件夹", shell.library.scan_recursive(),
		on_scan_recursive_value, &shell, false);
	add_label(lib, "关闭后仅扫描各目录顶层，子目录曲目将从曲库移除（重新开启即恢复）",
		12.0f, kMuted);
	// 封面纹理缓存：常驻显存的是「最近用过的封面」，切页后旧卡片的会被回收。
	const std::string cache = TZ("封面纹理缓存 ") +
		std::to_string(shell.cover_live) + TZ(" 张 · 上限 ") +
		std::to_string(kMaxCoverTextures) + TZ(" 张 · 已回收 ") +
		std::to_string(shell.cover_evicted) + TZ(" 张");
	add_label(lib, cache.c_str(), 12.0f, kMuted);
	// CPU 侧解码图像同样有上限：纹理被回收后再次显示不必重解 PNG。
	const auto& covers = shell.library.covers();
	const std::string mem_cache = TZ("封面内存缓存 ") +
		std::to_string(covers.memory_live()) + TZ(" 张 · 上限 ") +
		std::to_string(music::library::CoverCache::kMaxMemoryImages) +
		TZ(" 张 · 已回收 ") + std::to_string(covers.memory_evicted()) +
		" 张";
	add_label(lib, mem_cache.c_str(), 12.0f, kMuted);

	// 缺失曲目单独统计：目录被移动或移动硬盘没接时记录会保留并标 missing，
	// 用户看到数字才知道为什么列表里有几行是琥珀色的。
	std::size_t missing_count = 0;
	for (const auto& track : shell.library.tracks())
		if (track.missing)
			++missing_count;
	if (missing_count > 0)
	{
		const std::string missing = TZ("其中 ") + std::to_string(missing_count) +
			" 首文件缺失（目录可能已移动或磁盘未连接，接回来重新扫描即可恢复）";
		add_label(lib, missing.c_str(), 12.0f, kMissing);
	}

	{
		const auto groups = shell.library.duplicate_groups();
		std::size_t dup_tracks = 0;
		for (const auto& g : groups)
			dup_tracks += g.tracks.size();
		vgui_widget* dup_row = vgui_widget_add(lib, VGUI_PANEL, nullptr);
		vgui_widget_set_layout(dup_row, VGUI_LAYOUT_ROW);
		vgui_widget_set_align_items(dup_row, VGUI_ALIGN_CENTER);
		vgui_widget_set_justify(dup_row, VGUI_JUSTIFY_SPACE_BETWEEN);
		vgui_widget_set_size(dup_row, 0.0f, 44.0f);
		vgui_widget_set_gap(dup_row, 8.0f);
		make_flat(dup_row);
		const std::string dup_text = TZ("疑似重复 ") + std::to_string(groups.size()) +
			TZ(" 组 · ") + std::to_string(dup_tracks) + TZ(" 首（标题/艺术家/时长相同）");
		add_label(dup_row, dup_text.c_str(), 12.0f, kMuted);
		add_outlined_button(dup_row, "查看重复…", on_duplicates_click, &shell);
	}

	// 播放数据：歌单 / 历史 / 播放现场单独存一个 JSON，避免高频写大曲库。
	vgui_widget* pb = add_section_card(c, "播放数据");
	const std::string pb_summary = std::to_string(shell.store.playlists().size()) +
		TZ(" 个歌单 · ") + std::to_string(shell.store.history(0).size()) +
		TZ(" 条播放记录 · 累计播放 ") + std::to_string(shell.store.total_plays()) + TZ(" 次");
	add_label(pb, pb_summary.c_str(), 14.0f, kText);
	const std::string pb_path = TZ("数据文件：") +
		music::library::path_to_utf8(shell.store.storage_path());
	vgui_widget* pb_label = add_label(pb, pb_path.c_str(), 12.0f, kMuted);
	vgui_widget_set_max_size(pb_label, 620.0f, 0.0f);
	add_label(pb, "歌单与播放历史即时写入；队列、进度、音量、模式每 5 秒及退出时保存",
		12.0f, kMuted);
	{
		vgui_widget* backup_row = vgui_widget_add(pb, VGUI_PANEL, nullptr);
		vgui_widget_set_layout(backup_row, VGUI_LAYOUT_ROW);
		vgui_widget_set_align_items(backup_row, VGUI_ALIGN_CENTER);
		vgui_widget_set_size(backup_row, 0.0f, 44.0f);
		vgui_widget_set_gap(backup_row, 10.0f);
		make_flat(backup_row);
		add_outlined_button(backup_row, "导出备份…", on_backup_export_click, &shell);
		add_outlined_button(backup_row, "导入备份…", on_backup_import_click, &shell);
	}
	add_label(pb, "备份只包含 library.json 与 playback.json（不含封面缓存与 PCM 缓存，重新扫描即可重建）",
		12.0f, kMuted);

	// 性能：多显卡机器可切换优先使用的 GPU；GPU 设备只在启动时创建。
	vgui_widget* perf = add_section_card(c, "性能");
	add_switch_row(perf, "优先使用集成显卡（低功耗，重启后生效）",
		shell.gpu_prefer_low_power, on_gpu_prefer_low_power_value, &shell, false);
	add_label(perf, "多显卡机器可切换；切换后需要重启播放器。", 12.0f, kMuted);

	vgui_widget* appear = add_section_card(c, "外观");
	// 配色主题：一排按钮，当前主题用主色按钮高亮。控件颜色在创建时烘进
	// 去且拾色按主题二选一，切换后必须整树重建（apply_theme_choice 里已
	// 请求 rebuild；目标载荷随设置页重建回收，见 theme_targets）。
	{
		add_label(appear, "配色主题", 14.0f, kText);
		vgui_widget* theme_row = vgui_widget_add(appear, VGUI_PANEL, nullptr);
		vgui_widget_set_layout(theme_row, VGUI_LAYOUT_ROW);
		vgui_widget_set_align_items(theme_row, VGUI_ALIGN_CENTER);
		vgui_widget_set_gap(theme_row, 8.0f);
		vgui_widget_set_size(theme_row, 0.0f, 44.0f);
		make_flat(theme_row);
		for (int i = 0; i < theme_count(); ++i)
		{
			shell.theme_targets.emplace_back(
				std::make_unique<std::pair<Shell*, int>>(&shell, i));
			vgui_widget* button =
				i == shell.theme_index
					? add_primary_button(theme_row, kThemes[i].name,
						on_theme_button, shell.theme_targets.back().get())
					: add_outlined_button(theme_row, kThemes[i].name,
						on_theme_button, shell.theme_targets.back().get());
			vgui_widget_set_size(button, 76.0f, 28.0f);
		}
		add_label(appear, "Ctrl+T 依次循环切换；主题选择随 playback.json 持久化",
			12.0f, kMuted);
	}
	// 界面语言：中文 / English。切换即时生效并整树重建。
	{
		add_label(appear, "界面语言 / Language", 14.0f, kText);
		vgui_widget* lang_row = vgui_widget_add(appear, VGUI_PANEL, nullptr);
		vgui_widget_set_layout(lang_row, VGUI_LAYOUT_ROW);
		vgui_widget_set_align_items(lang_row, VGUI_ALIGN_CENTER);
		vgui_widget_set_gap(lang_row, 8.0f);
		vgui_widget_set_size(lang_row, 0.0f, 44.0f);
		make_flat(lang_row);
		const bool zh = music::i18n::current() == music::i18n::Language::Chinese;
		for (int i = 0; i < 2; ++i)
		{
			shell.language_targets.emplace_back(
				std::make_unique<std::pair<Shell*, int>>(&shell, i));
			const char* name = i == 0 ? "中文" : "English";
			vgui_widget* button =
				(i == 0 ? zh : !zh)
					? add_primary_button(lang_row, name,
						on_language_button, shell.language_targets.back().get())
					: add_outlined_button(lang_row, name,
						on_language_button, shell.language_targets.back().get());
			vgui_widget_set_size(button, 90.0f, 28.0f);
		}
	}
	add_switch_row(appear, "歌词频谱中央对称（中间高两边低）",
		shell.spectrum_centered, on_spectrum_centered_value, &shell, false);
	add_switch_row(appear, "歌词频谱流光变换（彩虹流动）",
		shell.spectrum_flow, on_spectrum_flow_value, &shell, false);
	add_switch_row(appear, "减少动画（悬停/勾选不再过渡）", shell.reduce_animations,
		on_reduce_animations_value, &shell, false);
	const auto frame_trial = shell.gpu_frame_trial_status;
	const bool requested_trial = shell.store.gpu_single_frame_trial();
	if (frame_trial != GpuFrameTrialStatus::Unavailable || requested_trial)
		add_switch_row(appear, "降低界面延迟（1 帧在途，试用）", requested_trial,
			on_gpu_single_frame_trial_value, &shell);
	if (frame_trial == GpuFrameTrialStatus::Unavailable)
		add_label(appear, "1 帧试用仅支持 Vulkan/VSYNC；本次使用渲染后端默认设置。",
			12.0f, kMuted);
	else
	{
		const char* status = "本次使用默认 2 帧。";
		if (frame_trial == GpuFrameTrialStatus::Single)
			status = "本次正在试用 1 帧。";
		else if (frame_trial == GpuFrameTrialStatus::Recovery)
			status = "本次安全回退到 2 帧；保存的开关不受影响。";
		else if (frame_trial == GpuFrameTrialStatus::Failed)
			status = "试用未能启用，本次使用默认 2 帧。";
		add_label(appear, status, 12.0f, kMuted);
		add_label(appear, "重启生效；减少在途帧可降低延迟，也可能降低高负载下的帧率。",
			12.0f, kMuted);
	}
	// 桌面歌词：开关、配色与文字描边。主题强调色在 update_desktop_lyrics
	// 里逐帧传入；独立歌词色/描边色/文本底色由 Shell 保存并即时套用。
	vgui_widget* dl = add_section_card(c, "桌面歌词");
	add_switch_row(dl, "桌面歌词（透明置顶、跟随进度染色）",
		shell.desktop_lyrics_on, on_desktop_lyrics_value, &shell, false);
	add_label(dl, shell.desktop_lyrics_on
		? "已开启：锁定状态鼠标穿透；点歌词右上角锁图标解锁后可拖动"
		: "已关闭：可在播放栏点「词」或按 Ctrl+Shift+L 开启", 12.0f, kMuted);
	add_switch_row(dl, "歌词颜色跟随主题强调色",
		shell.desktop_lyrics_follow_theme, on_desktop_lyrics_follow_theme_value,
		&shell, true);
	add_label(dl, shell.desktop_lyrics_follow_theme
		? "当前跟随主题：当前行高亮使用主题强调色"
		: "当前使用独立歌词色；点下方色块选择颜色", 12.0f, kMuted);
	if (!shell.desktop_lyrics_follow_theme)
		add_desktop_lyrics_color_row(dl, shell, 0, "歌词颜色");
	add_desktop_lyrics_color_row(dl, shell, 1, "描边颜色");
	add_desktop_lyrics_slider_row(dl, "描边宽度", 0.0f, 4.0f, 0.1f,
		shell.desktop_lyrics_stroke_width, on_desktop_lyrics_stroke_width,
		&shell, &shell.shown_desktop_lyrics_stroke_width,
		&shell.desktop_lyrics_stroke_width_label);
	add_desktop_lyrics_color_row(dl, shell, 3, "阴影颜色");
	add_desktop_lyrics_slider_row(dl, "阴影水平偏移", -6.0f, 6.0f, 0.2f,
		shell.desktop_lyrics_shadow_x, on_desktop_lyrics_shadow_x, &shell,
		&shell.shown_desktop_lyrics_shadow_x,
		&shell.desktop_lyrics_shadow_x_label);
	add_desktop_lyrics_slider_row(dl, "阴影垂直偏移", -6.0f, 6.0f, 0.2f,
		shell.desktop_lyrics_shadow_y, on_desktop_lyrics_shadow_y, &shell,
		&shell.shown_desktop_lyrics_shadow_y,
		&shell.desktop_lyrics_shadow_y_label);
	add_desktop_lyrics_color_row(dl, shell, 2, "文本底色（未播放部分）");
	add_label(dl, "描边与阴影即时生效，并随播放现场一起保存",
		12.0f, kMuted);
	// 恢复默认：跟随主题 + 默认描边色 + 白色未播放文字。
	vgui_widget* reset_row = vgui_widget_add(dl, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(reset_row, VGUI_LAYOUT_ROW);
	vgui_widget_set_justify(reset_row, VGUI_JUSTIFY_END);
	vgui_widget_set_align_items(reset_row, VGUI_ALIGN_CENTER);
	// 与 MIDI/EQ 按钮行同理：给 1px 描边留出裁剪余量。
	vgui_widget_set_size(reset_row, 0.0f, 44.0f);
	make_flat(reset_row);
	add_outlined_button(reset_row, "恢复默认颜色",
		on_desktop_lyrics_reset_colors, &shell);

	vgui_widget* playback = add_section_card(c, "播放");
	add_switch_row(playback, "交叉淡化（自动切歌平滑过渡）",
		shell.crossfade.enabled, on_crossfade_toggle, &shell, false);
	add_label(playback, shell.crossfade.enabled
		? "当前生效：本曲临近结尾时下一首淡入、本曲淡出，无缝衔接"
		: "已关闭：每首播完停止片刻再切下一首", 12.0f, kMuted);
	{
		// 淡化时长：太短听不出效果，太长会把安静的尾奏盖掉，0.5–12 秒。
		vgui_widget* row = vgui_widget_add(playback, VGUI_PANEL, nullptr);
		vgui_widget_set_layout(row, VGUI_LAYOUT_ROW);
		vgui_widget_set_align_items(row, VGUI_ALIGN_CENTER);
		vgui_widget_set_gap(row, 12.0f);
		vgui_widget_set_size(row, 0.0f, 30.0f);
		make_flat(row);
		add_label(row, "时长", 13.0f, kText);
		shell.crossfade_sec_slider = vgui_widget_add(row, VGUI_SLIDER, nullptr);
		vgui_widget_set_grow(shell.crossfade_sec_slider, 1.0f);
		vgui_widget_set_range(shell.crossfade_sec_slider, 0.5f, 12.0f);
		vgui_widget_set_step(shell.crossfade_sec_slider, 0.5f);
		vgui_widget_set_value(shell.crossfade_sec_slider,
			static_cast<float>(shell.crossfade.seconds));
		vgui_widget_set_accent(shell.crossfade_sec_slider, kAccent);
		vgui_widget_on_value(shell.crossfade_sec_slider,
			on_crossfade_seconds, &shell);
		shell.shown_crossfade_sec =
			format_crossfade_sec(shell.crossfade.seconds);
		shell.crossfade_sec_label = add_value_label(row,
			&shell.shown_crossfade_sec, 64.0f);
	}
	// 睡眠定时：真开关 + 剩余时间行内标签 + 时长预设。到点前 10 秒淡出、
	// 到点暂停；定时随会话有效，重启后默认关闭。
	// ReplayGain（P1）：按 RG 标签归一响度。切换立即作用于当前曲目。
	add_switch_row(playback, "按曲目响度归一", shell.rg_enabled,
		on_rg_enabled_value, &shell, false);
	{
		vgui_widget* devrow = vgui_widget_add(playback, VGUI_PANEL, nullptr);
		vgui_widget_set_layout(devrow, VGUI_LAYOUT_ROW);
		vgui_widget_set_align_items(devrow, VGUI_ALIGN_CENTER);
		vgui_widget_set_justify(devrow, VGUI_JUSTIFY_SPACE_BETWEEN);
		vgui_widget_set_size(devrow, 0.0f, 44.0f);
		vgui_widget_set_gap(devrow, 8.0f);
		make_flat(devrow);
		add_label(devrow, "输出设备", 14.0f, kText);
		vgui_widget* device_button = add_outlined_button(devrow,
			output_device_label(shell).c_str(), on_output_device_click, &shell);
		vgui_widget_set_size(device_button, 300.0f, 34.0f);
	}
	add_switch_row(playback, "睡眠定时（到点淡出并暂停）", shell.sleep_timer_on,
		on_sleep_timer_value, &shell, false);
	add_switch_row(playback, "开机启动", autostart_is_enabled(), on_autostart_value, &shell, false);
	add_switch_row(playback, "最小化到托盘", shell.minimize_to_tray,
		on_minimize_to_tray_value, &shell, false);
	add_switch_row(playback, "关联音频文件（双击用本播放器打开）", music::ui::file_association_enabled(), on_file_assoc_value, &shell, false);
	{
		add_label(playback, "全局快捷键（点组合键按钮后按下新组合录制，Esc 取消）", 13.0f, kText);
		const char* action_names[5] = { "播放/暂停", "下一首", "上一首", "音量 +", "音量 -" };
		for (int i = 0; i < 5; ++i)
		{
			vgui_widget* row = vgui_widget_add(playback, VGUI_PANEL, nullptr);
			vgui_widget_set_layout(row, VGUI_LAYOUT_ROW);
			vgui_widget_set_align_items(row, VGUI_ALIGN_CENTER);
			vgui_widget_set_size(row, 0.0f, 44.0f);
			vgui_widget_set_gap(row, 8.0f);
			make_flat(row);
			vgui_widget* name = add_label(row, action_names[i], 13.0f, kText);
			vgui_widget_set_size(name, 90.0f, 0.0f);
			auto* target = new HotkeyTarget{ &shell, i };
			shell.hotkey_targets.emplace_back(target);
			vgui_widget* button = add_outlined_button(row,
				hotkey_chord_text(shell.store.hotkeys()[static_cast<std::size_t>(i)]).c_str(),
				on_hotkey_capture_click, target);
			vgui_widget_set_size(button, 200.0f, 34.0f);
		}
	}
	shell.sleep_time_label = add_label(playback, "", 12.0f, kMuted);
	vgui_widget* sleeprow = vgui_widget_add(playback, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(sleeprow, VGUI_LAYOUT_ROW);
	vgui_widget_set_align_items(sleeprow, VGUI_ALIGN_CENTER);
	vgui_widget_set_size(sleeprow, 0.0f, 44.0f);
	vgui_widget_set_gap(sleeprow, 8.0f);
	make_flat(sleeprow);
	add_label(sleeprow, "时长", 12.0f, kMuted);
	for (const int minutes : {30, 60, 90, 120})
	{
		const std::string label = std::to_string(minutes) + TZ(" 分钟");
		add_outlined_button(sleeprow, label.c_str(), on_sleep_minutes_click,
			new SleepMinutesTarget{ &shell, minutes });
	}

	// 均衡器：参数已移入弹出对话框（竖排滑杆 + 数值框），这里只留入口。
	vgui_widget* eqc = add_section_card(c, "均衡器");
	shell.eq_status_label = add_label(eqc, shell.eq.enabled
		? "当前生效：输出先过前级增益，再逐段滤波"
		: "已关闭：音频直通输出，不做任何处理", 12.0f, kMuted);
	add_label(eqc, "十段图形均衡与前级增益：竖排滑杆可直接拖动，"
		"每段底端数值框支持精确输入，改动即时生效", 12.0f, kMuted);
	vgui_widget* eq_open_row = vgui_widget_add(eqc, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(eq_open_row, VGUI_LAYOUT_ROW);
	vgui_widget_set_align_items(eq_open_row, VGUI_ALIGN_CENTER);
	vgui_widget_set_justify(eq_open_row, VGUI_JUSTIFY_END);
	vgui_widget_set_size(eq_open_row, 0.0f, 44.0f);
	make_flat(eq_open_row);
	add_outlined_button(eq_open_row, "打开均衡器…", on_eq_launcher_click,
		&shell);

	// MIDI 调音（实验）：16 族 + 每族 11 项参数 + 律制 +
	// A4/主音量 + 试听。设置写内存由 5 秒节流带走并推送给播放引擎。
	{
		vgui_widget* mc = add_section_card(c, "MIDI 调音（实验）");
		add_label(mc, "自研算法合成零运行时依赖，参数直接作用于播放。",
			12.0f, kMuted);
		add_label(mc, "16 个音色族 × 每族 11 项参数，可配组合约 10^22 种。",
			12.0f, kMuted);
		for (int row = 0; row < 2; ++row)
		{
			vgui_widget* r = vgui_widget_add(mc, VGUI_PANEL, nullptr);
			vgui_widget_set_layout(r, VGUI_LAYOUT_ROW);
			vgui_widget_set_align_items(r, VGUI_ALIGN_CENTER);
			vgui_widget_set_gap(r, 6.0f);
			vgui_widget_set_size(r, 0.0f, 44.0f);
			make_flat(r);
			for (int col = 0; col < 8; ++col)
			{
				const int i = row * 8 + col;
				vgui_widget* b = add_outlined_button(r,
					music::audio::kTimbreFamilyNames[i],
					on_midi_family_click, &shell);
				vgui_widget_set_size(b, 68.0f, 30.0f);
				vgui_widget_set_border(b, kAccent,
					i == shell.midi_tuning.current_family ? 2.0f : 1.0f);
				shell.midi_family_buttons[i] = b;
			}
		}
		{
			vgui_widget* r = vgui_widget_add(mc, VGUI_PANEL, nullptr);
			vgui_widget_set_layout(r, VGUI_LAYOUT_ROW);
			vgui_widget_set_align_items(r, VGUI_ALIGN_CENTER);
			vgui_widget_set_gap(r, 8.0f);
			vgui_widget_set_size(r, 0.0f, 44.0f);
			make_flat(r);
			add_label(r, "律制", 13.0f, kText);
			for (int i = 0; i < 3; ++i)
			{
				vgui_widget* b = add_outlined_button(r,
					music::audio::tuning_system_name(
						music::audio::tuning_system_from_index(i)),
					on_midi_scale_click, &shell);
				vgui_widget_set_size(b, 88.0f, 30.0f);
				shell.midi_scale_buttons[i] = b;
			}
		}
		{
			vgui_widget* r = vgui_widget_add(mc, VGUI_PANEL, nullptr);
			vgui_widget_set_layout(r, VGUI_LAYOUT_ROW);
			vgui_widget_set_align_items(r, VGUI_ALIGN_CENTER);
			vgui_widget_set_gap(r, 12.0f);
			vgui_widget_set_size(r, 0.0f, 30.0f);
			make_flat(r);
			add_label(r, "A4 基准", 13.0f, kText);
			vgui_widget* s = vgui_widget_add(r, VGUI_SLIDER, nullptr);
			vgui_widget_set_grow(s, 1.0f);
			vgui_widget_set_range(s, 400.0f, 500.0f);
			vgui_widget_set_step(s, 1.0f);
			vgui_widget_set_value(s, static_cast<float>(shell.midi_tuning.a4_hz));
			vgui_widget_set_accent(s, kAccent);
			vgui_widget_on_value(s, on_midi_a4_value, &shell);
			char buf[32];
			std::snprintf(buf, sizeof(buf), "%.0f Hz", shell.midi_tuning.a4_hz);
			shell.shown_midi_a4 = buf;
			shell.midi_a4_label = add_value_label(r, &shell.shown_midi_a4, 64.0f);
		}
		{
			vgui_widget* r = vgui_widget_add(mc, VGUI_PANEL, nullptr);
			vgui_widget_set_layout(r, VGUI_LAYOUT_ROW);
			vgui_widget_set_align_items(r, VGUI_ALIGN_CENTER);
			vgui_widget_set_gap(r, 12.0f);
			vgui_widget_set_size(r, 0.0f, 30.0f);
			make_flat(r);
			add_label(r, "总音量", 13.0f, kText);
			vgui_widget* s = vgui_widget_add(r, VGUI_SLIDER, nullptr);
			vgui_widget_set_grow(s, 1.0f);
			vgui_widget_set_range(s, 0.0f, 1.0f);
			vgui_widget_set_step(s, 0.01f);
			vgui_widget_set_value(s,
				static_cast<float>(shell.midi_tuning.master_gain));
			vgui_widget_set_accent(s, kAccent);
			vgui_widget_on_value(s, on_midi_gain_value, &shell);
			char buf[32];
			std::snprintf(buf, sizeof(buf), "%.0f%%",
				shell.midi_tuning.master_gain * 100.0);
			shell.shown_midi_gain = buf;
			shell.midi_gain_label = add_value_label(r, &shell.shown_midi_gain, 64.0f);
		}
		const auto& voice = midi_current_voice(shell);
		for (int i = 0; i < music::audio::kVoiceParamCount; ++i)
		{
			vgui_widget* r = vgui_widget_add(mc, VGUI_PANEL, nullptr);
			vgui_widget_set_layout(r, VGUI_LAYOUT_ROW);
			vgui_widget_set_align_items(r, VGUI_ALIGN_CENTER);
			vgui_widget_set_gap(r, 12.0f);
			vgui_widget_set_size(r, 0.0f, 30.0f);
			make_flat(r);
			vgui_widget* name = add_label(r, kMidiParamControls[i].label,
				13.0f, kText);
			vgui_widget_set_size(name, 76.0f, 0.0f);
			const auto& control = kMidiParamControls[i];
			vgui_widget* s = vgui_widget_add(r, VGUI_SLIDER, nullptr);
			vgui_widget_set_grow(s, 1.0f);
			vgui_widget_set_range(s, control.min_value, control.max_value);
			vgui_widget_set_step(s, control.step);
			vgui_widget_set_value(s,
				static_cast<float>(midi_param_value(voice, i)));
			vgui_widget_set_accent(s, kAccent);
			vgui_widget_on_value(s, on_midi_param_value, &shell);
			shell.midi_param_sliders[i] = s;
			shell.shown_midi_param[i] =
				format_midi_param(i, midi_param_value(voice, i));
			shell.midi_param_labels[i] = add_value_label(r,
				&shell.shown_midi_param[i], 72.0f);
		}
		vgui_widget* buttons = vgui_widget_add(mc, VGUI_PANEL, nullptr);
		vgui_widget_set_layout(buttons, VGUI_LAYOUT_ROW);
		vgui_widget_set_justify(buttons, VGUI_JUSTIFY_END);
		vgui_widget_set_align_items(buttons, VGUI_ALIGN_CENTER);
		vgui_widget_set_gap(buttons, 8.0f);
		// 按钮自身高 34，行高必须留出描边/抗锯齿余量，否则底边会被父面板裁掉。
		vgui_widget_set_size(buttons, 0.0f, 44.0f);
		make_flat(buttons);
		add_outlined_button(buttons, "生成试听 WAV",
			on_midi_preview_click, &shell);
		add_outlined_button(buttons, "恢复默认",
			on_midi_reset_click, &shell);
	}

	vgui_widget* keys = add_section_card(c, "快捷键");
	add_label(keys, "Space 播放/暂停；←/→ 快退/快进 5 秒；Ctrl+←/→ 上一首/下一首", 12.0f, kMuted);
	add_label(keys, "↑/↓ 音量 ±5%；M 静音；L 或 F11 全屏歌词页", 12.0f, kMuted);
	add_label(keys, "Ctrl+O 打开文件；Ctrl+F 搜索；Ctrl+L 定位当前曲目", 12.0f, kMuted);
	add_label(keys, "Ctrl+Z 撤销移除；Ctrl+T 循环主题；Ctrl+Q 退出；Esc 清空搜索", 12.0f, kMuted);
	add_label(keys, "Alt+A/B 设置 A-B 循环起点/终点；Alt+X 清除", 12.0f, kMuted);
	add_label(keys, "Ctrl+Alt+Space 播放/暂停；Ctrl+Alt+←/→ 上一首/下一首；Ctrl+Alt+↑/↓ 音量（全局）", 12.0f, kMuted);
	add_label(keys, "[ / ] 降低/提高播放速度", 12.0f, kMuted);

	vgui_widget* about = add_section_card(c, "关于");
	add_label(about, "音乐 — 本地音乐播放器", 14.0f, kText);
	add_label(about, "基于 SDL3 · vgui · C++23", 12.0f, kMuted);
	add_label(about, "Portions of this software are copyright © The FreeType Project", 12.0f, kMuted);
	add_label(about, "(https://www.freetype.org/). All rights reserved.", 12.0f, kMuted);
	add_label(about, "设计稿：主页 / 全屏播放 / 设置（2026-11-05）", 12.0f, kMuted);

	// 恢复重建前的滚动位置（点预设/开关会整页重建）。
	if (shell.settings_scroll_y > 0.0f)
	{
		vgui_panel_set_scroll(page, 0.0f, shell.settings_scroll_y);
		// 只恢复一次：之后的用户滚动以面板实际值为准。
		shell.settings_scroll_y = 0.0f;
	}
}

void reset_search_refs(Shell& shell)
{
	if (shell.search_edit)
	{
		shell.search_focused = shell.current_page == Page::Songs && shell.ui &&
			vgui_get_focus(shell.ui) == shell.search_edit;
	}
	shell.search_edit = nullptr;
	shell.search_hint = nullptr;
	shell.search_list = nullptr;
	shell.pending_search_refresh = false;
}

void rebuild_content(Shell& shell)
{
	reset_search_refs(shell);
	// 离开队列页时置空引用，避免 refresh_player 访问已销毁控件。
	// 同时重置队列视图修订号：content 被清空后控件已销毁，回到队列页时必须
	// 重新填充列表，否则 update_queue_view 会因 revision 未变而跳过重填。
	shell.song_list = nullptr;
	shell.queue_history_panel = nullptr;
	shell.queue_history_list = nullptr;
	shell.queue_history_label = nullptr;
	shell.queue_history_expanded = false;   // 进队列页默认折叠
	shell.shown_history_valid = false;
	shell.queue_panel = nullptr;
	shell.queue_count = nullptr;
	shell.empty_card = nullptr;
	shell.next_up = nullptr;
	shell.playlist_list = nullptr;
	shell.playlist_tracks = nullptr;
	shell.playlist_name = nullptr;
	shell.shown_next_up.clear();
	shell.shown_queue_revision = static_cast<std::uint64_t>(-1);
	shell.shown_current = music::playback::PlayQueue::npos;
	// 计数标签是新建的（初始文本「0 首」），缓存不清会因「文本没变」跳过
	// 写入，标题栏就会一直显示 0 首。
	shell.shown_queue_count.clear();

	// 新一轮重建：旧内容区的控件马上要被销毁，此前的封面纹理全部转为
	// 「可能已无人引用」，只有本轮重新请求到的才留在缓存里。
	++shell.cover_epoch;

	// 设置页滚动位置要在销毁前取走（面板即将失效）。
	if (shell.current_page == Page::Settings && shell.settings_scroll)
	{
		float sx = 0.0f, sy = 0.0f;
		vgui_panel_get_scroll(shell.settings_scroll, &sx, &sy);
		shell.settings_scroll_y = sy;
	}

	vgui_widget_clear(shell.content);
	// 内层滚动面板随内容区销毁：留着悬垂指针，下次进设置页在重建开头
	// 读滚动位置会摸已释放的内存（实测崩溃）。
	shell.settings_scroll = nullptr;
	// 上一轮的专辑卡载荷随卡片一起失效，统一回收。
	shell.album_card_targets.clear();
	// 均衡器预设按钮的载荷同理。
	shell.eq_preset_targets.clear();
	// 均衡器控件随内容区一起销毁，清空悬垂指针。
	shell.eq_status_label = nullptr;
	shell.eq_preamp_slider = nullptr;
	shell.eq_preamp_label = nullptr;
	for (auto*& s : shell.eq_band_sliders) s = nullptr;
	for (auto*& l : shell.eq_gain_labels) l = nullptr;
	// 主题/语言按钮的载荷同理。
	shell.theme_targets.clear();
	shell.hotkey_targets.clear();
	shell.hotkey_capture_action = -1;
	shell.language_targets.clear();
	// 桌面歌词配色行：拾色器是 detached 弹窗，必须显式销毁；行载荷随
	// 设置页一起回收。
	for (auto& row : shell.desktop_lyrics_color_rows)
		if (row->picker)
			vgui_editor_color_picker_destroy(row->picker);
	shell.desktop_lyrics_color_rows.clear();
	// 可见曲目列表随页面重建：留着上一页的残量会让「本页没填列表却双击
	// 某行」按旧列表入队。
	shell.song_view.clear();
	shell.artist_view.clear();
	const bool profile = SDL_getenv("MUSIC_LIB_PROFILE") != nullptr;
	const std::uint64_t t_page = profile ? SDL_GetTicks() : 0;
	switch (shell.current_page)
	{
	case Page::Home:      build_home(shell);   break;
	case Page::Songs:     build_songs(shell);  break;
	case Page::Albums:    build_albums(shell); break;
	case Page::Artists:   build_artists(shell);break;
	case Page::Playlists: build_playlists(shell); break;
	case Page::Queue:     build_queue(shell);  break;
	case Page::Settings:  build_settings(shell); break;
	case Page::ScanResults: build_scan_results(shell); break;
	case Page::Lyrics:    break;   // 全屏骨架由 build_lyrics_layout 负责
	}
	if (profile)
		std::fprintf(stderr, "[profile] build page %d = %llums (%zu rows)\n",
			static_cast<int>(shell.current_page),
			static_cast<unsigned long long>(SDL_GetTicks() - t_page),
			shell.song_view.size());
	trim_cover_textures(shell);
}

// ---- 骨架 ----
void build_top_bar(vgui_context* ui, Shell& shell)
{
	vgui_widget* root = vgui_root(ui);
	vgui_widget* top = vgui_widget_add(root, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(top, VGUI_LAYOUT_ROW);
	vgui_widget_set_align_items(top, VGUI_ALIGN_CENTER);
	vgui_widget_set_size(top, 0.0f, kTopBarH);
	vgui_widget_set_padding(top, 20.0f, 0.0f, 20.0f, 0.0f);
	vgui_widget_set_gap(top, 10.0f);
	vgui_widget_set_background(top, kTopBar);

	add_label(top, "音乐", 20.0f, kText);
	// 品牌标签 grow 撑满中段：右侧按钮组（歌词/打开音频/扫描曲库）保持
	// 靠右——搜索框移走前由它的 grow 1.0f 顶开，现在由这里接管。
	vgui_widget* brand = add_label(top, "本地音乐库", 13.0f, kMuted);
	vgui_widget_set_grow(brand, 1.0f);

	// 搜索框已移入歌曲页（build_songs）：搜索是歌曲页的功能，放在全局
	// 顶栏反而让人以为在别的页也能搜。
	add_outlined_button(top, "歌词", on_lyrics_entry_click, &shell);
	add_primary_button(top, "打开音频", on_open_click, &shell);
	add_outlined_button(top, "扫描曲库", on_scan_click, &shell);
}

void build_sidebar_into(vgui_widget* body, Shell& shell)
{
	vgui_widget* side = vgui_widget_add(body, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(side, VGUI_LAYOUT_COLUMN);
	vgui_widget_set_align_items(side, VGUI_ALIGN_STRETCH);
	vgui_widget_set_size(side, kSideBarW, 0.0f);
	vgui_widget_set_padding(side, 14.0f, 16.0f, 14.0f, 16.0f);
	vgui_widget_set_gap(side, 6.0f);
	vgui_widget_set_background(side, kSideBar);

	add_section_label(side, "音乐库");
	for (int i = 0; i < kNavCount; ++i)
	{
		NavRow r = add_nav_row(side, kNavLabels[i], kSideGlyphs[i],
			kText, kMuted);
		r.action = 0;
		r.page = i;
		vgui_widget_on_event(r.row, on_side_row_event, &shell);
		shell.nav_rows[i] = r;
	}

	add_section_label(side, "我的歌单");
	int shown_playlists = 0;
	for (const auto& pl : shell.store.playlists())
	{
		if (shown_playlists++ >= 6)
			break;   // 侧边栏高度有限，完整列表在歌单页
		NavRow r = add_nav_row(side, pl.name.c_str(),
			kSideGlyphs[kGlyphPlaylists], kText, kMuted);
		r.action = 1;
		r.playlist_id = pl.id;
		vgui_widget_on_event(r.row, on_side_row_event, &shell);
		shell.extra_rows.push_back(r);
	}

	// 撑开剩余高度的占位面板也要去掉默认底色/边框，否则会出现一块深色方块。
	vgui_widget* spacer = vgui_widget_add(side, VGUI_PANEL, nullptr);
	vgui_widget_set_grow(spacer, 1.0f);
	vgui_widget_set_background(spacer, kTransparent);
	vgui_widget_set_border(spacer, kTransparent, 0.0f);

	// “+ 新建歌单”：描边按钮，图标与文本同上方导航行左对齐（文本不再自带 "+"）。
	NavRow new_pl = add_nav_row(side, "新建歌单",
		kSideGlyphs[kGlyphNewPlaylist], kAccent, kAccent);
	vgui_widget_set_border(new_pl.row, kAccent, 1.0f);
	new_pl.action = 2;
	vgui_widget_on_event(new_pl.row, on_side_row_event, &shell);
	shell.extra_rows.push_back(new_pl);
}

// 纯图标按钮：PANEL 作点击目标 / 底色 / 圆角，VGUI_IMAGE 画程序化字形。
// 与导航行同理：子控件必须关闭输入，否则 hit-test 停在 IMAGE 上，
// PANEL 收不到 CLICK。VGUI_BUTTON 的 icon API 只画 GPU 原生纹理，
// 我们生成的 CPU 纹理必须走 VGUI_IMAGE 才能显示。
struct IconButton
{
	vgui_widget* box = nullptr;
	vgui_widget* icon = nullptr;
};

IconButton add_icon_button(vgui_widget* parent, vgui_texture* tex,
	float w, float h, float glyph, vgui_color bg, vgui_color tint, float rounding)
{
	IconButton b;
	b.box = vgui_widget_add(parent, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(b.box, VGUI_LAYOUT_ROW);
	vgui_widget_set_align_items(b.box, VGUI_ALIGN_CENTER);
	vgui_widget_set_justify(b.box, VGUI_JUSTIFY_CENTER);
	vgui_widget_set_size(b.box, w, h);
	vgui_widget_set_rounding(b.box, rounding);
	vgui_widget_set_padding(b.box, 0.0f, 0.0f, 0.0f, 0.0f);
	vgui_widget_set_gap(b.box, 0.0f);
	vgui_widget_set_background(b.box, bg);
	vgui_widget_set_border(b.box, kTransparent, 0.0f);

	b.icon = vgui_widget_add(b.box, VGUI_IMAGE, nullptr);
	vgui_widget_set_size(b.icon, glyph, glyph);
	vgui_image_set_texture(b.icon, tex);
	vgui_image_set_tint(b.icon, tint);
	vgui_widget_set_border(b.icon, kTransparent, 0.0f);
	vgui_widget_set_input_enabled(b.icon, 0);
	return b;
}

// 波形与滑块共用同一矩形，按原生滑块的滑钮中心范围布点。
// 波形只负责画柱；滑轨、焦点、拖动捕获和键盘仍由原滑块负责。
void draw_waveform(vgui_widget*, ovg_ctx_cb* cb, rvg_t* vg,
	float x, float y, float w, float h, float, void* user)
{
	const auto& shell = *static_cast<const Shell*>(user);
	vgui_style style{};
	vgui_context_get_style(shell.ui, &style);
	const float scale = vgui_context_get_ui_scale(shell.ui);
	const float inset = std::min(w * 0.5f, style.slider.knob_radius);
	const float span = w - 2.0f * inset;
	if (span < scale)
		return;

	// 解码进度：底部一条半透明色带，按已解码区间分段绘制。后台从播放头
	// 往后解，跳转后会立刻看到播放头右侧亮起，而不是从 0 慢慢推进。
	if (!shell.decode_ranges.empty() && shell.slider_duration_ms > 0.0)
	{
		const float band_h = std::max(2.0f, 2.0f * scale);
		const float band_y = y + h - band_h;
		// 色带要跟整条滑轨等长（滑轨两端各留一个 knob_radius 给滑钮），
		// 所以按控件宽度映射，而不是滑钮中心的可动范围：后者两端各短一个
		// knob_radius，截图中解码色带就比灰色滑轨短了一截。
		const auto band_x = [&](double fraction)
		{
			return x + static_cast<float>(fraction) * w;
		};
		cb->new_path(vg);
		for (const auto& r : shell.decode_ranges)
		{
			const double a = std::clamp(r.first, 0.0, 1.0);
			const double b = std::clamp(r.second, 0.0, 1.0);
			if (b <= a)
				continue;
			const float begin_x = band_x(a);
			const float end_x = band_x(b);
			cb->rectangle(vg, begin_x, band_y, end_x - begin_x, band_h);
		}
		cb->set_source_rgba(vg, ((kAccent >> 16) & 0xFF) / 255.0f,
			((kAccent >> 8) & 0xFF) / 255.0f, (kAccent & 0xFF) / 255.0f, 0.35f);
		cb->fill(vg);
	}

	const auto& peaks = shell.waveform.peaks();
	if (peaks.empty() || shell.slider_duration_ms <= 0.0)
		return;

	const float baseline = y + (h - style.slider.track_thickness) * 0.5f - scale;
	const float max_height = baseline - y - scale;
	if (max_height < scale)
		return;

	const auto bars = std::min(peaks.size(), static_cast<std::size_t>(
		std::clamp(span / (3.5f * scale), 1.0f, 144.0f)));
	const float pitch = span / static_cast<float>(bars);
	const float bar_w = pitch * 0.63f;
	const float value = vgui_widget_get_value(shell.seek);
	const auto played = static_cast<std::size_t>(std::clamp(
		value / static_cast<float>(shell.slider_duration_ms), 0.0f, 1.0f) * bars);
	const bool rtl = vgui_context_get_direction(shell.ui) == VGUI_DIRECTION_RTL;
	const auto paint = [&](std::size_t first, std::size_t end, vgui_color color, float opacity) {
		if (first == end)
			return;
		cb->new_path(vg);
		for (std::size_t i = first; i < end; ++i)
		{
			const auto begin = peaks.begin() + (i * peaks.size() / bars);
			const auto finish = peaks.begin() + ((i + 1) * peaks.size() / bars);
			const float peak = *std::max_element(begin, finish);
			const float height = std::max(scale, max_height * peak);
			const float col = static_cast<float>(rtl ? bars - 1 - i : i);
			cb->rectangle(vg, x + inset + col * pitch + (pitch - bar_w) * 0.5f,
				baseline - height, bar_w, height);
		}
		cb->set_source_rgba(vg, ((color >> 16) & 0xFF) / 255.0f,
			((color >> 8) & 0xFF) / 255.0f, (color & 0xFF) / 255.0f, opacity);
		cb->fill(vg);
	};
	paint(0, played, kAccent, 1.0f);
	paint(played, bars, kMuted, 0.65f);
}

void layout_player_bar(Shell& shell, int pixel_width)
{
	auto& bar = shell.player_bar;
	const float scale = vgui_context_get_ui_scale(shell.ui);
	const float width = static_cast<float>(pixel_width) / scale;
	if (width == bar.width)
		return;
	bar.width = width;
	const bool compact = width < kPlayerBarCompactAt;
	auto* progress_parent = compact ? bar.frame : bar.center;
	if (vgui_widget_get_parent(bar.progress) != progress_parent)
	{
		// 保留原滑块（包括焦点），但不把布局切换前的鼠标捕获带进新行。
		if (shell.seek_button)
			vgui_input_cancel(shell.ui);
		vgui_widget_attach(progress_parent, bar.progress);
	}

	const float left_width = compact ? std::clamp(width - 360.0f, 40.0f, 248.0f) : 248.0f;
	const float cover_size = compact ? 40.0f : 52.0f;
	const float row_pad = compact ? 8.0f : 18.0f;
	const float row_vpad = compact ? 4.0f : 10.0f;
	vgui_style style{};
	vgui_context_get_style(shell.ui, &style);
	const float pad = compact ? 0.0f : style.panel.padding / scale;
	for (auto* panel : {bar.left, bar.center, bar.controls, bar.volume_box})
		vgui_widget_set_padding(panel, pad, pad, pad, pad);
	vgui_widget_set_size(bar.row, 0.0f, compact ? 54.0f : kPlayerBarH);
	vgui_widget_set_padding(bar.row, row_pad, row_vpad, row_pad, row_vpad);
	vgui_widget_set_gap(bar.row, compact ? 8.0f : 18.0f);
	vgui_widget_set_gap(bar.left, compact ? 8.0f : 12.0f);
	vgui_widget_set_size(bar.left, left_width, 0.0f);
	vgui_widget_set_size(bar.cover, cover_size, cover_size);
	vgui_widget_set_size(shell.player_cover, cover_size, cover_size);
	vgui_widget_set_font_size(shell.player_note, std::round(cover_size * 0.8f));
	vgui_widget_set_visible(bar.info, left_width >= 108.0f);
	vgui_widget_set_gap(bar.controls, compact ? 4.0f : 6.0f);
	vgui_widget_set_margin(bar.progress, compact ? 8.0f : 0.0f,
		compact ? 2.0f : 0.0f, compact ? 8.0f : 0.0f, 0.0f);
	vgui_widget_set_size(bar.volume_box, compact ? 72.0f : 150.0f, 0.0f);
	vgui_widget_set_gap(bar.volume_box, compact ? 4.0f : 10.0f);
	vgui_widget_set_size(shell.volume, compact ? 50.0f : 110.0f, 20.0f);
	// 均衡器入口占 36px：中等及窄窗口隐藏它，保证进度条与播放控制不被挤压；
	// 设置页始终保留「打开均衡器…」入口。
	if (shell.eq_launcher_button)
		vgui_widget_set_visible(shell.eq_launcher_button, width >= 900.0f ? 1 : 0);
	if (shell.speed_button)
		vgui_widget_set_visible(shell.speed_button, width >= 900.0f ? 1 : 0);
	if (shell.mini_button)
		vgui_widget_set_visible(shell.mini_button, width >= 900.0f ? 1 : 0);
}

std::string playback_speed_text(int pct)
{
	if (pct % 100 == 0)
		return std::to_string(pct / 100) + "×";
	const int whole = pct / 100, frac = pct % 100;
	if (frac % 10 == 0)
		return std::to_string(whole) + "." + std::to_string(frac / 10) + "×";
	return std::to_string(whole) + "." + (frac < 10 ? "0" : "") + std::to_string(frac) + "×";
}

void apply_playback_speed(Shell& shell, int pct, bool announce)
{
	pct = std::clamp(pct, 50, 200);
	shell.playback_speed_pct = pct;
	shell.store.set_playback_speed_pct(pct);
	if (shell.audio)
		shell.audio->set_speed(static_cast<double>(pct) / 100.0);
	if (shell.speed_label)
		vgui_widget_set_text(shell.speed_label, playback_speed_text(pct).c_str());
	persist_now(shell);
	if (announce)
		show_notice(shell, TZ("播放速度：") + playback_speed_text(pct), 1500);
}

void cycle_playback_speed(Shell& shell, int dir)
{
	static constexpr int kSteps[] = { 50, 75, 100, 125, 150, 175, 200 };
	int index = 2;
	for (int i = 0; i < 7; ++i)
	{
		if (kSteps[i] == shell.playback_speed_pct)
			index = i;
	}
	index = std::clamp(index + dir, 0, 6);
	apply_playback_speed(shell, kSteps[index], true);
}

void on_speed_click(vgui_widget* widget, const vgui_event* event, void* user)
{
	(void)widget;
	if (!event || event->type != VGUI_EVENT_CLICK || !user)
		return;
	cycle_playback_speed(*static_cast<Shell*>(user), 1);
}

void build_player_bar(vgui_context* ui, Shell& shell)
{
	vgui_widget* root = vgui_root(ui);
	auto& layout = shell.player_bar;
	layout.frame = vgui_widget_add(root, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(layout.frame, VGUI_LAYOUT_COLUMN);
	vgui_widget_set_align_items(layout.frame, VGUI_ALIGN_STRETCH);
	vgui_widget_set_justify(layout.frame, VGUI_JUSTIFY_CENTER);
	vgui_widget_set_size(layout.frame, 0.0f, kPlayerBarH);
	vgui_widget_set_padding(layout.frame, 0.0f, 0.0f, 0.0f, 0.0f);
	vgui_widget_set_gap(layout.frame, 0.0f);
	vgui_widget_set_background(layout.frame, kPlayerBar);
	vgui_widget_set_border(layout.frame, kTransparent, 0.0f);

	vgui_widget* bar = layout.row = vgui_widget_add(layout.frame, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(bar, VGUI_LAYOUT_ROW);
	vgui_widget_set_align_items(bar, VGUI_ALIGN_STRETCH);
	make_flat(bar);

	// ---- 左：封面 + 曲目信息（固定宽度，与设计稿一致）----
	vgui_widget* left = layout.left = vgui_widget_add(bar, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(left, VGUI_LAYOUT_ROW);
	vgui_widget_set_align_items(left, VGUI_ALIGN_CENTER);
	make_flat(left);

	vgui_widget* cover = layout.cover = vgui_widget_add(left, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(cover, VGUI_LAYOUT_COLUMN);
	vgui_widget_set_align_items(cover, VGUI_ALIGN_CENTER);
	vgui_widget_set_justify(cover, VGUI_JUSTIFY_CENTER);
	vgui_widget_set_padding(cover, 0.0f, 0.0f, 0.0f, 0.0f);
	vgui_widget_set_gap(cover, 0.0f);
	vgui_widget_set_background(cover, pick(0xFF233046, 0xFFDCE7FF));
	vgui_widget_set_rounding(cover, kRadiusCover);

	// 无封面占位用文本 ♪（字体矢量，字号 = 矩形三分之一，与歌词页同
	// 比例）；有真实封面时文本隐藏、图片铺满。可见性由 refresh_player
	// 按封面有无切换（vgui 布局对隐藏控件不占空间）。
	shell.player_note = add_label(cover, "♪", 42.0f, kAccent);
	vgui_widget_set_input_enabled(shell.player_note, 0);
	shell.player_cover = vgui_widget_add(cover, VGUI_IMAGE, nullptr);
	vgui_widget_set_rounding(shell.player_cover, kRadiusCover);
	vgui_image_set_texture(shell.player_cover, shell.cover_placeholder);
	vgui_image_set_tint(shell.player_cover, kAccent);
	vgui_image_set_fit(shell.player_cover, VGUI_IMAGE_FIT_COVER);
	vgui_widget_set_border(shell.player_cover, kTransparent, 0.0f);
	vgui_widget_set_input_enabled(shell.player_cover, 0);
	vgui_widget_set_visible(shell.player_cover, 0);
	// 酷我式交互：点播放栏封面进入全屏歌词页。子 IMAGE 已关输入，
	// PANEL 才收得到 CLICK。
	vgui_widget_set_cursor(cover, VGUI_CURSOR_HAND);
	vgui_widget_on_event(cover, on_lyrics_entry_click, &shell);

	vgui_widget* info = layout.info = vgui_widget_add(left, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(info, VGUI_LAYOUT_COLUMN);
	vgui_widget_set_align_items(info, VGUI_ALIGN_START);
	vgui_widget_set_justify(info, VGUI_JUSTIFY_CENTER);
	vgui_widget_set_grow(info, 1.0f);
	vgui_widget_set_gap(info, 4.0f);
	// PANEL 默认带 theme.panel_bg，会在播放栏上盖出一块黑框。
	make_flat(info);
	shell.now_playing = add_label(info, "未在播放", 15.0f, kText);
	vgui_widget_set_max_size(shell.now_playing, 176.0f, 0.0f);
	shell.status = add_label(info, "选择一首歌曲开始", 12.0f, kMuted);
	vgui_widget_set_max_size(shell.status, 176.0f, 0.0f);

	// ---- 中：控制按钮在上、进度条在下（设计稿 01 的播放栏结构）----
	vgui_widget* center = layout.center = vgui_widget_add(bar, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(center, VGUI_LAYOUT_COLUMN);
	vgui_widget_set_align_items(center, VGUI_ALIGN_STRETCH);
	vgui_widget_set_justify(center, VGUI_JUSTIFY_CENTER);
	vgui_widget_set_grow(center, 1.0f);
	vgui_widget_set_gap(center, 4.0f);
	make_flat(center);

	vgui_widget* controls = layout.controls = vgui_widget_add(center, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(controls, VGUI_LAYOUT_ROW);
	vgui_widget_set_align_items(controls, VGUI_ALIGN_CENTER);
	vgui_widget_set_justify(controls, VGUI_JUSTIFY_CENTER);
	vgui_widget_set_size(controls, 0.0f, 40.0f);
	make_flat(controls);

	constexpr float kCtrlBox = 34.0f;   // 两侧控制按钮：正方形点击区
	constexpr float kCtrlGlyph = 18.0f;
	constexpr float kPlayBox = 40.0f;   // 中央播放：蓝色主按钮
	constexpr float kPlayGlyph = 20.0f;

	IconButton shuffle = add_icon_button(controls, shell.icon_shuffle,
		kCtrlBox, kCtrlBox, kCtrlGlyph, kTransparent, kMuted, 8.0f);
	shell.shuffle_button = shuffle.box;
	shell.shuffle_icon = shuffle.icon;
	vgui_widget_on_event(shuffle.box, on_toggle_click, &shell);

	IconButton prev = add_icon_button(controls, shell.icon_prev,
		kCtrlBox, kCtrlBox, kCtrlGlyph, kTransparent, kText, 8.0f);
	shell.prev_button = prev.box;
	vgui_widget_on_event(prev.box, on_prev_click, &shell);

	IconButton play = add_icon_button(controls, shell.icon_play,
		kPlayBox, kPlayBox, kPlayGlyph, kAccent, kWhite, 12.0f);
	shell.play_button = play.box;
	shell.play_icon = play.icon;
	vgui_widget_on_event(play.box, on_play_click, &shell);

	IconButton next = add_icon_button(controls, shell.icon_next,
		kCtrlBox, kCtrlBox, kCtrlGlyph, kTransparent, kText, 8.0f);
	shell.next_button = next.box;
	vgui_widget_on_event(next.box, on_next_click, &shell);

	IconButton repeat = add_icon_button(controls, shell.icon_repeat,
		kCtrlBox, kCtrlBox, kCtrlGlyph, kTransparent, kMuted, 8.0f);
	shell.repeat_button = repeat.box;
	shell.repeat_icon = repeat.icon;
	vgui_widget_on_event(repeat.box, on_toggle_click, &shell);

	// 单曲循环角标：贴在循环按钮右侧，只在 One 模式显示。
	shell.repeat_badge = add_label(controls, "1", 12.0f, kAccent);
	vgui_widget_set_size(shell.repeat_badge, 8.0f, 16.0f);
	vgui_widget_set_text_align(shell.repeat_badge, 0.0f, 1.0f);
	vgui_widget_set_visible(shell.repeat_badge, 0);

	vgui_widget* progress = layout.progress = vgui_widget_add(center, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(progress, VGUI_LAYOUT_ROW);
	vgui_widget_set_align_items(progress, VGUI_ALIGN_CENTER);
	vgui_widget_set_size(progress, 0.0f, 28.0f);
	vgui_widget_set_gap(progress, 10.0f);
	make_flat(progress);

	// 时间贴在进度条两端（设计稿：1:23 ——●———— 3:45），比单行「1:23 / 3:45」更省宽度。
	shell.time_cur = add_label(progress, "0:00", 12.0f, kMuted);
	vgui_widget_set_size(shell.time_cur, 40.0f, 20.0f);
	vgui_widget_set_text_align(shell.time_cur, 1.0f, 0.5f);

	vgui_widget* timeline = vgui_widget_add(progress, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(timeline, VGUI_LAYOUT_ABSOLUTE);
	vgui_widget_set_size(timeline, 0.0f, 28.0f);
	vgui_widget_set_grow(timeline, 1.0f);
	vgui_widget_set_padding(timeline, 0.0f, 0.0f, 0.0f, 0.0f);
	make_flat(timeline);
	vgui_widget* waveform = vgui_widget_add(timeline, VGUI_CUSTOM, nullptr);
	vgui_widget_set_anchor(waveform, VGUI_ANCHOR_STRETCH, VGUI_ANCHOR_STRETCH, 0.0f, 0.0f, 0);
	vgui_widget_set_input_enabled(waveform, 0);
	make_flat(waveform);
	vgui_custom_set_draw(waveform, draw_waveform, &shell);

	shell.seek = vgui_widget_add(timeline, VGUI_SLIDER, nullptr);
	vgui_widget_set_anchor(shell.seek, VGUI_ANCHOR_STRETCH, VGUI_ANCHOR_STRETCH, 0.0f, 0.0f, 0);
	vgui_widget_set_padding(shell.seek, 0.0f, 0.0f, 0.0f, 0.0f);
	vgui_widget_set_range(shell.seek, 0.0f, 1.0f);
	vgui_widget_set_step(shell.seek, 0.0f);
	vgui_widget_set_value(shell.seek, 0.0f);
	vgui_widget_set_accent(shell.seek, kAccent);
	vgui_widget_on_event(shell.seek, on_seek_event, &shell);

	shell.time_total = add_label(progress, "0:00", 12.0f, kMuted);
	vgui_widget_set_size(shell.time_total, 40.0f, 20.0f);
	vgui_widget_set_text_align(shell.time_total, 0.0f, 0.5f);

	// ---- 右：迷你播放器开关（独立置顶小窗）----
	vgui_widget* mini_box = vgui_widget_add(bar, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(mini_box, VGUI_LAYOUT_ROW);
	vgui_widget_set_align_items(mini_box, VGUI_ALIGN_CENTER);
	vgui_widget_set_justify(mini_box, VGUI_JUSTIFY_CENTER);
	vgui_widget_set_size(mini_box, 44.0f, 36.0f);
	vgui_widget_set_rounding(mini_box, 8.0f);
	vgui_widget_set_background(mini_box, kTransparent);
	vgui_widget_set_border(mini_box, kTransparent, 0.0f);
	shell.mini_button = mini_box;
	vgui_widget* mini_icon = add_label(mini_box, "迷你", 12.0f, kMuted);
	vgui_widget_set_size(mini_icon, 36.0f, 24.0f);
	vgui_widget_set_text_align(mini_icon, 0.5f, 0.5f);
	vgui_widget_set_input_enabled(mini_icon, 0);
	vgui_widget_set_cursor(mini_box, VGUI_CURSOR_HAND);
	vgui_widget_set_tooltip(mini_box, "迷你播放器");
	vgui_widget_on_event(mini_box, on_mini_click, &shell);

	// ---- 右：桌面歌词开关（点击切换，开启时强调色高亮）----
	vgui_widget* lyrics_box = vgui_widget_add(bar, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(lyrics_box, VGUI_LAYOUT_ROW);
	vgui_widget_set_align_items(lyrics_box, VGUI_ALIGN_CENTER);
	vgui_widget_set_justify(lyrics_box, VGUI_JUSTIFY_CENTER);
	vgui_widget_set_size(lyrics_box, 36.0f, 36.0f);
	vgui_widget_set_rounding(lyrics_box, 8.0f);
	vgui_widget_set_background(lyrics_box, kTransparent);
	vgui_widget_set_border(lyrics_box, kTransparent, 0.0f);
	shell.desktop_lyrics_button = lyrics_box;
	shell.desktop_lyrics_icon = add_label(lyrics_box, "词", 16.0f, kMuted);
	vgui_widget_set_size(shell.desktop_lyrics_icon, 24.0f, 24.0f);
	vgui_widget_set_text_align(shell.desktop_lyrics_icon, 0.5f, 0.5f);
	vgui_widget_set_input_enabled(shell.desktop_lyrics_icon, 0);
	vgui_widget_set_cursor(lyrics_box, VGUI_CURSOR_HAND);
	vgui_widget_set_tooltip(lyrics_box, "桌面歌词（Ctrl+Shift+L）");
	vgui_widget_on_event(lyrics_box, on_desktop_lyrics_click, &shell);
	style_desktop_lyrics_button(shell);

	// ---- 右：播放速度（点击循环切换 0.5–2.0×；[ / ] 同效）----
	vgui_widget* speed_box = vgui_widget_add(bar, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(speed_box, VGUI_LAYOUT_ROW);
	vgui_widget_set_align_items(speed_box, VGUI_ALIGN_CENTER);
	vgui_widget_set_justify(speed_box, VGUI_JUSTIFY_CENTER);
	vgui_widget_set_size(speed_box, 44.0f, 36.0f);
	vgui_widget_set_rounding(speed_box, 8.0f);
	vgui_widget_set_background(speed_box, kTransparent);
	vgui_widget_set_border(speed_box, kTransparent, 0.0f);
	shell.speed_button = speed_box;
	shell.speed_label = add_label(speed_box, playback_speed_text(shell.playback_speed_pct).c_str(), 13.0f, kMuted);
	vgui_widget_set_size(shell.speed_label, 36.0f, 24.0f);
	vgui_widget_set_text_align(shell.speed_label, 0.5f, 0.5f);
	vgui_widget_set_input_enabled(shell.speed_label, 0);
	vgui_widget_set_cursor(speed_box, VGUI_CURSOR_HAND);
	vgui_widget_set_tooltip(speed_box, "播放速度（[ / ] 调节）");
	vgui_widget_on_event(speed_box, on_speed_click, &shell);

	// ---- 右：均衡器入口（点击弹出竖排配置对话框）----
	vgui_widget* eq_box = vgui_widget_add(bar, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(eq_box, VGUI_LAYOUT_ROW);
	vgui_widget_set_align_items(eq_box, VGUI_ALIGN_CENTER);
	vgui_widget_set_justify(eq_box, VGUI_JUSTIFY_CENTER);
	vgui_widget_set_size(eq_box, 36.0f, 36.0f);
	vgui_widget_set_rounding(eq_box, 8.0f);
	vgui_widget_set_background(eq_box, kTransparent);
	vgui_widget_set_border(eq_box, kTransparent, 0.0f);
	shell.eq_launcher_button = eq_box;
	shell.eq_launcher_icon = add_label(eq_box, "均", 15.0f,
		shell.eq.enabled ? kAccent : kMuted);
	vgui_widget_set_size(shell.eq_launcher_icon, 24.0f, 24.0f);
	vgui_widget_set_text_align(shell.eq_launcher_icon, 0.5f, 0.5f);
	vgui_widget_set_input_enabled(shell.eq_launcher_icon, 0);
	vgui_widget_set_cursor(eq_box, VGUI_CURSOR_HAND);
	vgui_widget_set_tooltip(eq_box, "均衡器设置");
	vgui_widget_on_event(eq_box, on_eq_launcher_click, &shell);

	// ---- 右：音量（喇叭图标 + 细滑条）----
	vgui_widget* vol_box = layout.volume_box = vgui_widget_add(bar, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(vol_box, VGUI_LAYOUT_ROW);
	vgui_widget_set_align_items(vol_box, VGUI_ALIGN_CENTER);
	vgui_widget_set_justify(vol_box, VGUI_JUSTIFY_END);
	make_flat(vol_box);

	// 音量：随档位切换的文本图标（静音/低/中/高），与左侧栏图标同表。
	shell.volume_icon = add_label(vol_box, kSideGlyphs[kGlyphVolumeHigh],
		16.0f, kMuted);
	vgui_widget_set_size(shell.volume_icon, 18.0f, 0.0f);
	vgui_widget_set_text_align(shell.volume_icon, 0.5f, 0.5f);
	vgui_widget_set_input_enabled(shell.volume_icon, 0);
	shell.volume = vgui_widget_add(vol_box, VGUI_SLIDER, nullptr);
	vgui_widget_set_range(shell.volume, 0.0f, 100.0f);
	vgui_widget_set_step(shell.volume, 1.0f);
	vgui_widget_set_value(shell.volume, 80.0f);
	vgui_widget_set_accent(shell.volume, kAccent);
	vgui_widget_on_value(shell.volume, on_volume_value, &shell);
	update_volume_icon(shell);

	int width = 0;
	vgui_context_get_size(ui, &width, nullptr);
	layout_player_bar(shell, width);
}

// 冒烟测试单独测几何，不改主窗口或系统 DPI；同一棵树要能来回缩放。
bool test_player_bar_layout(font_familys_t* fonts)
{
	Shell shell;
	std::unique_ptr<vgui_context, decltype(&vgui_destroy)> ui(vgui_create(fonts, 15.0f), vgui_destroy);
	if (!ui)
		return false;
	shell.ui = ui.get();
	apply_theme(shell.ui);
	auto* root = vgui_root(shell.ui);
	vgui_widget_set_layout(root, VGUI_LAYOUT_COLUMN);
	vgui_widget_set_align_items(root, VGUI_ALIGN_STRETCH);
	vgui_context_set_size(shell.ui, 1120, 200);
	build_player_bar(shell.ui, shell);
	vgui_widget_set_visible(shell.repeat_badge, 1);
	vgui_set_focus(shell.ui, shell.seek);
	for (float scale : {1.0f, 1.5f, 2.0f})
	{
		vgui_context_set_ui_scale(shell.ui, scale);
		for (int width : {1120, 760, 759, 640, 400, 1120})
		{
			const int pixels = static_cast<int>(width * scale);
			vgui_context_set_size(shell.ui, pixels, static_cast<int>(200 * scale));
			layout_player_bar(shell, pixels);
			float sx, sy, sw, sh, cy, ch, tx, tw;
			vgui_widget_get_rect(shell.seek, &sx, &sy, &sw, &sh);
			vgui_widget_get_rect(shell.play_button, nullptr, &cy, nullptr, &ch);
			vgui_widget_get_rect(shell.time_total, &tx, nullptr, &tw, nullptr);
			const bool compact = width < kPlayerBarCompactAt;
			const auto hit_center = [&](vgui_widget* widget) {
				float x, y, w, h;
				vgui_widget_get_rect(widget, &x, &y, &w, &h);
				return vgui_hit_test(shell.ui, x + w * 0.5f, y + h * 0.5f) == widget;
			};
			if (sw < (compact ? 0.6f * pixels : 100.0f * scale) ||
				sx < 0 || cy + ch > sy || tx + tw > pixels ||
				!hit_center(shell.shuffle_button) || !hit_center(shell.repeat_button) ||
				!hit_center(shell.volume) || !hit_center(shell.player_bar.cover) ||
				vgui_get_focus(shell.ui) != shell.seek ||
				vgui_hit_test(shell.ui, sx + sw * 0.5f, sy + sh * 0.5f) != shell.seek)
			{
				std::fprintf(stderr, "[smoke-test] player bar layout failed at %d logical px / %.0f%%\n",
					width, scale * 100.0f);
				return false;
			}
		}
	}
	return true;
}

// ---- 全屏歌词页（参考酷我音乐「歌词写真」）----
// 结构与主界面不同：不画顶栏/侧边栏，root = [header(← 返回), 主体, 播放栏]。
// 因此进入/离开必须整棵 UI 重建（pending_ui_rebuild），不能只 rebuild_content。

void enter_lyrics(Shell& shell)
{
	if (shell.current_page == Page::Lyrics)
		return;
	shell.lyrics_return_page = shell.current_page;
	shell.current_page = Page::Lyrics;
	shell.pending_ui_rebuild = true;
}

void leave_lyrics(Shell& shell)
{
	if (shell.current_page != Page::Lyrics)
		return;
	shell.lyrics_plain_scroll_x = shell.lyrics_plain_scroll_y = 0.0f;
	shell.current_page = shell.lyrics_return_page == Page::Lyrics
		? Page::Home : shell.lyrics_return_page;
	shell.pending_ui_rebuild = true;
}

void on_lyrics_entry_click(vgui_widget* widget, const vgui_event* event, void* user)
{
	(void)widget;
	if (!event || event->type != VGUI_EVENT_CLICK || !user)
		return;
	enter_lyrics(*static_cast<Shell*>(user));
}

void on_lyrics_back_click(vgui_widget* widget, const vgui_event* event, void* user)
{
	(void)widget;
	if (!event || event->type != VGUI_EVENT_CLICK || !user)
		return;
	leave_lyrics(*static_cast<Shell*>(user));
}

std::string format_lyrics_offset(int ms)
{
	return ms == 0 ? std::string("0ms")
		: (ms > 0 ? "+" : "") + std::to_string(ms) + "ms";
}

// 歌词偏移滑杆：拖动逐事件触发，只改内存值（capture_session 随会话节流落盘，
// 退出也走同一条捕获路径）；高亮/跟随/点击跳转下一帧即按新偏移生效。
void on_lyrics_offset_value(vgui_widget* widget, float value, void* user)
{
	(void)widget;
	auto* shell = static_cast<Shell*>(user);
	if (!shell)
		return;
	shell->lyrics_offset_ms = std::clamp(
		static_cast<int>(std::lround(value)), -2000, 2000);
	shell->shown_lyrics_offset = format_lyrics_offset(shell->lyrics_offset_ms);
}

void on_lyrics_offset_reset(vgui_widget* widget, const vgui_event* event, void* user)
{
	(void)widget;
	if (!event || event->type != VGUI_EVENT_CLICK || !user)
		return;
	auto* shell = static_cast<Shell*>(user);
	// set_value 会回调 on_lyrics_offset_value 统一刷新数值标签；
	// 滑杆还没建好时直接写内存值并刷标签。
	shell->lyrics_offset_ms = 0;
	shell->shown_lyrics_offset = format_lyrics_offset(0);
	if (shell->lyrics_offset_slider)
		vgui_widget_set_value(shell->lyrics_offset_slider, 0.0f);
}

void on_lyric_line_click(vgui_widget* widget, const vgui_event* event, void* user)
{
	(void)widget;
	if (!event || event->type != VGUI_EVENT_CLICK || !user)
		return;
	const auto* target = static_cast<Shell::LyricTarget*>(user);
	if (!target || !target->shell)
		return;
	Shell& shell = *target->shell;
	if (!shell.audio || target->revision != shell.lyrics_revision ||
		target->index >= shell.lyrics.lines.size())
		return;
	// 跳转目标同样扣掉校准偏移：点哪一行就听到哪一句的起唱点。
	const double at = std::max(0.0,
		shell.lyrics.lines[target->index].time_ms - shell.lyrics_offset_ms);
	const auto snap = shell.audio->snapshot();
	if (snap.advance_path != shell.lyrics_path || !shell.audio->seek(at, snap.playback_id))
		return;
	shell.lyrics_follow_at = 0;   // 立即恢复自动跟随
	show_notice(shell, "已跳转到所选歌词", 1400);
}

// 用户手动滚动后暂停自动跟随 3 秒；程序化滚动（每帧平滑推进）不算干预。
void on_lyrics_scroll(vgui_widget* panel, float x, float y, void* user)
{
	(void)panel;
	auto* shell = static_cast<Shell*>(user);
	if (!shell || shell->lyrics_scroll_programmatic)
		return;
	if (!shell->lyrics.plain_lines.empty())
	{
		shell->lyrics_plain_scroll_x = x;
		shell->lyrics_plain_scroll_y = y;
		return;
	}
	shell->lyrics_follow_at = SDL_GetTicks() + 3000;
	shell->lyrics_scroll_current = y;
}

// 上下留白 = 半个视口，配合「scroll_y = 当前行索引 × 行高」把当前行
// 恒定停在中线；比按像素估算标签位置稳，也不受面板 padding 影响。
vgui_widget* add_lyrics_pad(Shell& shell)
{
	vgui_widget* pad = vgui_widget_add(shell.lyrics_scroll, VGUI_PANEL, nullptr);
	vgui_widget_set_size(pad, 0.0f,
		std::max(0.0f, shell.lyrics_view_h * 0.5f - kLyricRowH * 0.5f));
	make_flat(pad);
	vgui_widget_set_input_enabled(pad, 0);
	return pad;
}

// 卡拉 OK 行绘制：先画底字，再把进度色文字裁切到已播放宽度后覆盖。
// 进度由 update_lyrics 每帧写入 LyricRow，行重排只发生在当前行变化时。
void draw_lyric_row(vgui_widget* widget, ovg_ctx_cb* cb, rvg_t* vg,
	float x, float y, float w, float h, float dt, void* user)
{
	(void)dt;
	auto* row = static_cast<Shell::LyricRow*>(user);
	if (!row || !cb || !vg || !widget || row->text.empty() ||
		w <= 1.0f || h <= 1.0f)
		return;
	// 滚动容器把视口外的行裁成 0 尺寸 scissor。这里必须提前返回：
	// vgui_custom_draw_text_sized 遇到空裁剪会退回按行矩形绘制，让上下
	// 不可见的歌词重新漏出来。
	int view[4] = { 0, 0, 0, 0 };
	if (cb->get_clip_rect)
	{
		cb->get_clip_rect(vg, view);
		if (view[2] == 0 || view[3] == 0)
			return;
	}
	// vgui_custom_draw_text 会把行透明度乘进颜色，与原来的 label 一致。
	vgui_custom_draw_text_sized(widget, cb, vg, row->text.c_str(),
		x, y, w, h, row->base_color, 0.5f, 0.5f, 0.0f);
	if (!row->karaoke || (row->progress.begin_byte == 0 && row->progress.fraction == 0.0f))
		return;
	const float text_w = vgui_widget_measure_text(widget, row->text.c_str());
	if (text_w <= 0.5f)
		return;
	const float left = x + (w - text_w) * 0.5f;
	const float fill = lyric_highlight_width(widget, row->text, 0.0f, text_w, row->progress);
	const bool rtl = row->rtl && row->progress.end_byte;
	// 与当前 scissor 取交集，滚动时不会把进度色画到可视区外。
	int saved[4] = { 0, 0, 0, 0 };
	int has_saved = 0;
	if (cb->get_clip_rect)
	{
		cb->get_clip_rect(vg, saved);
		has_saved = saved[2] > 0 && saved[3] > 0;
	}
	int x0 = static_cast<int>(std::floor(rtl ? left + text_w - fill : left));
	int y0 = static_cast<int>(std::floor(y));
	int x1 = static_cast<int>(std::ceil(left + (rtl ? text_w : fill)));
	int y1 = static_cast<int>(std::ceil(y + h));
	if (has_saved)
	{
		x0 = std::max(x0, saved[0]);
		y0 = std::max(y0, saved[1]);
		x1 = std::min(x1, saved[0] + saved[2]);
		y1 = std::min(y1, saved[1] + saved[3]);
	}
	if (x1 <= x0 || y1 <= y0)
		return;
	if (cb->clip_rect)
		cb->clip_rect(vg, x0, y0, x1 - x0, y1 - y0);
	vgui_custom_draw_text_sized(widget, cb, vg, row->text.c_str(),
		x, y, w, h, row->karaoke_color, 0.5f, 0.5f, 0.0f);
	if (has_saved && cb->set_clip_rect)
		cb->set_clip_rect(vg, saved);
	else if (cb->clip_rect)
		cb->clip_rect(vg, 0, 0, -1, -1);
}

void rebuild_lyrics_rows(Shell& shell)
{
	shell.lyrics_labels.clear();
	shell.lyrics_top_pad = nullptr;
	shell.lyrics_bottom_pad = nullptr;
	if (!shell.lyrics_scroll)
		return;
	// 先销毁旧行再释放它们的回调载荷：控件可能在 clear 过程中仍持有
	// LyricTarget*，反过来会留下悬垂指针。
	vgui_widget_clear(shell.lyrics_scroll);
	shell.lyrics_targets.clear();
	shell.lyrics_rows.clear();
	const bool empty = shell.lyrics.empty();
	const bool plain = !shell.lyrics.plain_lines.empty();
	if (shell.lyrics_hint)
		vgui_widget_set_visible(shell.lyrics_hint,
			empty && (shell.lyrics_path.empty() || shell.lyrics_ready) ? 1 : 0);
	vgui_widget_set_text(shell.lyrics_action, empty ? "" : plain
		? "手动滚动查看歌词" : "点击歌词行可跳转到对应时间");
	vgui_widget_set_visible(shell.lyrics_scroll, empty ? 0 : 1);
	if (empty)
		return;

	vgui_panel_set_scrollable(shell.lyrics_scroll, plain ? 1 : 0, 1);
	if (plain)
	{
		for (const auto& text : shell.lyrics.plain_lines)
		{
			auto* label = add_label(shell.lyrics_scroll, text.c_str(), 18.0f, kText);
			vgui_widget_set_size(label, 0.0f, 32.0f);
			// 保留自然宽度，超宽行可横向滚动，不裁掉两端。
			vgui_widget_set_align_self(label, VGUI_ALIGN_START);
			vgui_widget_set_input_enabled(label, 0);
		}
		vgui_panel_set_scroll(shell.lyrics_scroll,
			shell.lyrics_plain_scroll_x, shell.lyrics_plain_scroll_y);
		return;
	}

	shell.lyrics_top_pad = add_lyrics_pad(shell);
	const std::size_t count = shell.lyrics.lines.size();
	shell.lyrics_labels.reserve(count);
	shell.lyrics_targets.reserve(count);
	for (std::size_t i = 0; i < count; ++i)
	{
		const std::string& text = shell.lyrics.lines[i].text;
		vgui_widget* row = vgui_widget_add(shell.lyrics_scroll, VGUI_PANEL, nullptr);
		vgui_widget_set_layout(row, VGUI_LAYOUT_ROW);
		vgui_widget_set_align_items(row, VGUI_ALIGN_CENTER);
		vgui_widget_set_justify(row, VGUI_JUSTIFY_CENTER);
		vgui_widget_set_size(row, 0.0f, kLyricRowH);
		make_flat(row);
		vgui_widget_set_cursor(row, VGUI_CURSOR_HAND);
		// 行文字用 VGUI_CUSTOM 自绘：底字 + 按进度裁切的进度色，
		// 实现逐字染色的卡拉 OK 效果（label 只能整行单色）。
		vgui_widget* label = vgui_widget_add(row, VGUI_CUSTOM, nullptr);
		// VGUI_CUSTOM 默认继承面板底色和 1px 边框，会显示成行线框。
		make_flat(label);
		vgui_widget_set_grow(label, 1.0f);
		vgui_widget_set_size(label, 0.0f, kLyricRowH);
		vgui_widget_set_font_size(label, 16.0f);
		vgui_widget_set_opacity(label, 0.22f);
		// 子标签吃掉点击就没法 seek，输入必须关掉。
		vgui_widget_set_input_enabled(label, 0);
		auto line = std::make_unique<Shell::LyricRow>();
		line->text = text.empty() ? "· · ·" : text;
		line->rtl = shell.lyrics.lines[i].rtl;
		line->base_color = kMuted;
		line->karaoke_color = kAccent;
		vgui_widget_set_text(label, line->text.c_str());
		vgui_custom_set_draw(label, draw_lyric_row, line.get());
		vgui_custom_set_clip_content(label, 1);
		shell.lyrics_labels.push_back(label);
		shell.lyrics_rows.push_back(std::move(line));
		auto target = std::make_unique<Shell::LyricTarget>(
			Shell::LyricTarget{ &shell, i, shell.lyrics_revision });
		vgui_widget_on_event(row, on_lyric_line_click, target.get());
		shell.lyrics_targets.push_back(std::move(target));
	}
	shell.lyrics_bottom_pad = add_lyrics_pad(shell);
	vgui_panel_set_scroll_listener(shell.lyrics_scroll, on_lyrics_scroll, &shell);
	vgui_panel_set_scroll(shell.lyrics_scroll, 0.0f, 0.0f);
	shell.lyrics_scroll_current = 0.0f;
}

// 当前行：白色底字 + 已播放部分用主题色覆盖（卡拉 OK）；其余行不分
// 已播放/未播放，都按与当前行的距离逐级淡出，保持原有配色不变。只在
// 「当前行索引变化」时整列重刷（约每 2~4 秒一次），逐字进度由
// update_lyrics 每帧写入 LyricRow，不触发重排。
void style_lyric_lines(Shell& shell, std::size_t active, bool leading)
{
	for (std::size_t i = 0; i < shell.lyrics_labels.size(); ++i)
	{
		vgui_widget* label = shell.lyrics_labels[i];
		Shell::LyricRow* row = i < shell.lyrics_rows.size()
			? shell.lyrics_rows[i].get() : nullptr;
		const int d = std::abs(static_cast<int>(i) - static_cast<int>(active));
		const bool current = d == 0;
		float size = 15.0f;
		vgui_color color = kMuted;
		float opacity = 0.22f;
		if (current)
		{
			size = 21.0f;
			color = kText;   // 底字；已播放部分由进度色覆盖
			opacity = 1.0f;
		}
		else if (d == 1)
		{
			size = 18.0f;
			color = kText;
			opacity = 0.78f;
		}
		else if (d == 2)
		{
			size = 16.0f;
			opacity = 0.55f;
		}
		else
		{
			opacity = std::max(0.12f, 0.38f - (d - 3) * 0.06f);
		}
		vgui_widget_set_font_size(label, size);
		vgui_widget_set_opacity(label, opacity);
		if (row)
		{
			row->base_color = color;
			row->karaoke_color = kAccent;
			row->karaoke = current && !leading;
			if (!row->karaoke)
				row->progress = {};
		}
	}
}

std::string current_lyrics_path(const Shell& shell, const music::audio::Snapshot& snap)
{
	// 引擎的 advance_path 是「实际在播的文件」，交叉淡化转正后也会更新，
	// 比只看 UI 队列更早反映切歌。
	if (!snap.advance_path.empty())
		return snap.advance_path;
	if (const auto* cur = shell.queue.current())
		return cur->path;
	return {};
}

void refresh_lyrics_data(Shell& shell, const std::string& path)
{
	if (path != shell.lyrics_path)
	{
		shell.lyrics_path = path;
		shell.lyrics = {};
		shell.lyrics_ready = false;
		++shell.lyrics_revision;
		shell.lyrics_plain_scroll_x = shell.lyrics_plain_scroll_y = 0.0f;
		shell.lyrics_rows_dirty = true;
		shell.lyrics_active = music::library::Lyrics::npos;
		shell.lyrics_leading = true;
		shell.lyrics_follow_at = 0;
	}
	if (shell.lyrics_job.valid() &&
		shell.lyrics_job.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready)
	{
		music::library::Lyrics loaded;
		try { loaded = shell.lyrics_job.get(); }
		catch (const std::exception& e) { std::fprintf(stderr, "[lyrics] %s\n", e.what()); }
		if (shell.lyrics_job_revision == shell.lyrics_revision)
		{
			shell.lyrics = std::move(loaded);
			shell.lyrics_ready = true;
			++shell.lyrics_revision;
			shell.lyrics_rows_dirty = true;
		}
	}
	if (!path.empty() && !shell.lyrics_ready && !shell.lyrics_job.valid())
	{
		// 只留一个读任务。切歌不等待磁盘；旧结果完成后不提交，再读最新曲目。
		shell.lyrics_job_revision = shell.lyrics_revision;
		try
		{
			shell.lyrics_job = std::async(std::launch::async, music::library::load_lyrics, path);
		}
		catch (const std::system_error& e)
		{
			std::fprintf(stderr, "[lyrics] %s\n", e.what());
			shell.lyrics_ready = true;
			++shell.lyrics_revision;
			shell.lyrics_rows_dirty = true;
		}
	}
}

void update_lyrics(Shell& shell, const music::audio::Snapshot& snap)
{
	if (shell.current_page != Page::Lyrics)
		return;
	const std::string path = current_lyrics_path(shell, snap);
	refresh_lyrics_data(shell, path);
	if (shell.lyrics_rows_dirty && shell.lyrics_scroll)
	{
		shell.lyrics_scroll_programmatic = true;
		rebuild_lyrics_rows(shell);
		shell.lyrics_scroll_programmatic = false;
		shell.lyrics_rows_dirty = false;
	}

	// 左侧唱片信息：曲库标签优先，回退到 LRC 元数据 / 解码器标题。
	const music::library::Track* track =
		path.empty() ? nullptr : shell.library.find_by_path(path);
	std::string title = track && !track->title.empty()
		? track->title : shell.lyrics.title;
	// 曲库与 LRC 都没有标签时才回退解码器标题（无标签文件通常是文件名），
	// 这样起播前后左侧标题不会从「夜航」突然跳成「lyric-a」。
	if (title.empty())
		title = snap.title;
	if (title.empty())
		title = "未在播放";
	std::string artist = track && !track->artist.empty()
		? track->artist : shell.lyrics.artist;
	std::string album = track && !track->album.empty()
		? track->album : shell.lyrics.album;
	std::string source;
	if (!shell.lyrics.source.empty())
		source = TZ("歌词：") + music::library::path_to_utf8(
			music::library::path_from_utf8(shell.lyrics.source).filename());
	else if (shell.lyrics.embedded)
		source = shell.lyrics.lines.empty() ? "内嵌歌词 · 无时间轴" : "内嵌歌词";
	else if (!path.empty())
		source = shell.lyrics_ready ? "未找到可用歌词" : "正在读取歌词…";
	set_text(shell.lyrics_title, shell.shown_lyrics_title, title);
	set_text(shell.lyrics_artist, shell.shown_lyrics_artist,
		artist.empty() ? "未知艺术家" : artist);
	set_text(shell.lyrics_album, shell.shown_lyrics_album, album);
	set_text(shell.lyrics_source, shell.shown_lyrics_source, source);

	const std::string cover_key = track ? track->cover : std::string();
	if (shell.lyrics_cover && shell.shown_lyrics_cover != cover_key)
	{
		shell.shown_lyrics_cover = cover_key;
		vgui_texture* tex = cover_texture(shell, cover_key);
		vgui_widget_set_visible(shell.lyrics_note, tex ? 0 : 1);
		vgui_widget_set_visible(shell.lyrics_cover, tex ? 1 : 0);
		vgui_image_set_texture(shell.lyrics_cover,
			tex ? tex : shell.cover_placeholder);
		vgui_image_set_tint(shell.lyrics_cover,
			tex ? static_cast<vgui_color>(0xFFFFFFFFu) : kAccent);
		vgui_image_set_fit(shell.lyrics_cover, VGUI_IMAGE_FIT_COVER);
	}

	if (!shell.lyrics_scroll)
		return;
	float view_h = 0.0f;
	vgui_widget_get_rect(shell.lyrics_scroll, nullptr, nullptr, nullptr, &view_h);
	if (view_h > 1.0f && std::fabs(view_h - shell.lyrics_view_h) > 0.5f)
	{
		shell.lyrics_view_h = view_h;
		const float pad = std::max(0.0f, view_h * 0.5f - kLyricRowH * 0.5f);
		if (shell.lyrics_top_pad)
			vgui_widget_set_size(shell.lyrics_top_pad, 0.0f, pad);
		if (shell.lyrics_bottom_pad)
			vgui_widget_set_size(shell.lyrics_bottom_pad, 0.0f, pad);
	}
	if (shell.lyrics.lines.empty())
		return;

	// 校准偏移：正值让歌词提前（与 LRC [offset:] 同口径），等价于把播放位置
	// 往后拨 offset 再去比行时间；高亮、行进度与逐字进度共用同一个 lyric_pos。
	const double lyric_pos = std::max(0.0,
		snap.position_ms + shell.lyrics_offset_ms);
	const std::size_t at = shell.lyrics.highlight_at(lyric_pos);
	const bool leading = at == music::library::Lyrics::npos;
	const std::size_t shown = leading ? 0 : at;
	if (shown != shell.lyrics_active || leading != shell.lyrics_leading)
	{
		shell.lyrics_active = shown;
		shell.lyrics_leading = leading;
		style_lyric_lines(shell, shown, leading);
	}

	// 只更新当前段的进度，不重排；普通 LRC 仍按行插值。
	if (leading)
	{
		if (!shell.lyrics_rows.empty())
			shell.lyrics_rows[0]->progress = {};
	}
	else if (shown < shell.lyrics_rows.size())
	{
		const auto& line = shell.lyrics.lines[shown];
		shell.lyrics_rows[shown]->progress = line.progress_at(lyric_pos,
			shell.lyrics.end_at(shown, snap.duration_ms));
	}
	if (SDL_GetTicks() < shell.lyrics_follow_at)
		return;

	float content_h = 0.0f;
	vgui_panel_get_content_size(shell.lyrics_scroll, nullptr, &content_h);
	const float max_scroll = std::max(0.0f, content_h - shell.lyrics_view_h);
	const float target = std::min(
		static_cast<float>(shown) * kLyricRowH, max_scroll);
	float next = shell.lyrics_scroll_current +
		(target - shell.lyrics_scroll_current) * 0.20f;
	if (std::fabs(target - next) < 0.6f)
		next = target;
	if (std::fabs(next - shell.lyrics_scroll_current) < 0.05f)
		return;
	shell.lyrics_scroll_current = next;
	shell.lyrics_scroll_programmatic = true;
	vgui_panel_set_scroll(shell.lyrics_scroll, 0.0f, next);
	shell.lyrics_scroll_programmatic = false;
}

// 歌词页底部频谱条：矢量绘制（VGUI_CUSTOM），无需每帧上传纹理。
// 数据来自 AudioEngine 的真实 FFT，已按「可听位置」对齐；这里只做
// 上升快/下降慢的平滑、峰值保持与配色。
// 封面环形频谱：容器自绘，先画圆角卡底，再沿圆角方周长向外放射 64 根频谱条
// （封面图是本控件的子控件，画在其上）。频谱值只读底部频谱条已平滑的结果，
// 避免与 draw_spectrum 重复做 dt 平滑；慢一帧对静止环无可见影响。
void draw_cover_ring(vgui_widget*, ovg_ctx_cb* cb, rvg_t* vg,
	float x, float y, float w, float h, float dt, void* user)
{
	(void)dt;
	if (!cb || !vg || w <= 1.0f || h <= 1.0f)
		return;
	Shell& shell = *static_cast<Shell*>(user);
	const float cx = x + w * 0.5f, cy = y + h * 0.5f;
	constexpr float kCoverHalf = 110.0f;   // 220px 封面
	cb->new_path(vg);
	cb->rounded_rectangle(vg, cx - kCoverHalf, cy - kCoverHalf,
		kCoverHalf * 2, kCoverHalf * 2, 20.0f);
	cb->set_source_rgba(vg, static_cast<float>((kCard >> 16) & 0xFFu) / 255.0f,
		static_cast<float>((kCard >> 8) & 0xFFu) / 255.0f,
		static_cast<float>(kCard & 0xFFu) / 255.0f,
		static_cast<float>((kCard >> 24) & 0xFFu) / 255.0f);
	cb->fill(vg);
	if (!shell.audio)
		return;

	constexpr float kOffset = 8.0f;
	constexpr float kCorner = 20.0f + kOffset;
	const float half = kCoverHalf + kOffset;
	const float hs = half - kCorner;               // 半条直边长
	constexpr float kArc = 1.5707963f * kCorner;   // 每角弧长
	const float perimeter = 8.0f * hs + 4.0f * kArc;
	constexpr std::size_t kBars = 64;
	constexpr float kPi = 3.14159265f;

	auto point_at = [&](float s, float& px, float& py, float& nx, float& ny) {
		float acc = 0.0f;
		auto straight_seg = [&](float len, float sx, float sy, float dx, float dy,
			float nnx, float nny) -> bool {
			if (s < acc + len)
			{
				const float t = s - acc;
				px = sx + dx * t;
				py = sy + dy * t;
				nx = nnx;
				ny = nny;
				return true;
			}
			acc += len;
			return false;
		};
		auto arc_seg = [&](float ccx, float ccy, float a0) -> bool {
			if (s < acc + kArc)
			{
				const float a = a0 + (s - acc) / kCorner;
				nx = std::cos(a);
				ny = std::sin(a);
				px = ccx + kCorner * nx;
				py = ccy + kCorner * ny;
				return true;
			}
			acc += kArc;
			return false;
		};
		if (straight_seg(hs, 0, -half, 1, 0, 0, -1)) return;
		if (arc_seg(hs, -hs, -kPi * 0.5f)) return;
		if (straight_seg(2 * hs, half, -hs, 0, 1, 1, 0)) return;
		if (arc_seg(hs, hs, 0.0f)) return;
		if (straight_seg(2 * hs, hs, half, -1, 0, 0, 1)) return;
		if (arc_seg(-hs, hs, kPi * 0.5f)) return;
		if (straight_seg(2 * hs, -half, hs, 0, -1, -1, 0)) return;
		if (arc_seg(-hs, -hs, kPi)) return;
		px = -hs + (s - acc);
		py = -half;
		nx = 0;
		ny = -1;
	};

	struct Rgb { float r, g, b; };
	const Rgb low = { static_cast<float>((kAccent >> 16) & 0xFFu) / 255.0f,
		static_cast<float>((kAccent >> 8) & 0xFFu) / 255.0f,
		static_cast<float>(kAccent & 0xFFu) / 255.0f };
	const Rgb mid = { 0.24f, 0.85f, 0.78f };
	const Rgb high = { 0.68f, 0.46f, 1.00f };
	auto mix = [](Rgb a, Rgb b, float t) {
		return Rgb{ a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t };
	};

	for (std::size_t i = 0; i < kBars; ++i)
	{
		const float t = static_cast<float>(i) / static_cast<float>(kBars - 1);
		const float v = std::pow(std::clamp(shell.spectrum_display[i], 0.0f, 1.0f), 0.78f);
		float px = 0, py = 0, nx = 0, ny = 0;
		point_at((static_cast<float>(i) + 0.5f) * perimeter / static_cast<float>(kBars),
			px, py, nx, ny);
		const float len = 3.0f + v * 26.0f;
		const float tx = -ny, ty = nx, hw = 3.4f;
		const float bx = cx + px, by = cy + py;
		const float tipx = bx + nx * len, tipy = by + ny * len;
		const float tw = hw * 0.55f;
		cb->new_path(vg);
		cb->move_to(vg, bx - tx * hw, by - ty * hw);
		cb->line_to(vg, bx + tx * hw, by + ty * hw);
		cb->line_to(vg, tipx + tx * tw, tipy + ty * tw);
		cb->line_to(vg, tipx - tx * tw, tipy - ty * tw);
		cb->close_path(vg);
		const Rgb c = t < 0.5f ? mix(low, mid, t * 2.0f) : mix(mid, high, (t - 0.5f) * 2.0f);
		cb->set_source_rgba(vg, c.r, c.g, c.b, v > 0.02f ? 0.9f : 0.35f);
		cb->fill(vg);
	}
}

void draw_spectrum(vgui_widget*, ovg_ctx_cb* cb, rvg_t* vg,
	float x, float y, float w, float h, float dt, void* user)
{
	if (!cb || !vg || w <= 1.0f || h <= 1.0f)
		return;
	Shell& shell = *static_cast<Shell*>(user);
	if (!shell.audio)
		return;

	constexpr std::size_t kBands = music::audio::kSpectrumBands;
	std::array<float, kBands> target{};
	shell.audio->read_spectrum(target.data(), kBands);

	const float step = std::clamp(dt, 0.001f, 0.100f);
	for (std::size_t i = 0; i < kBands; ++i)
	{
		const float rate = target[i] > shell.spectrum_display[i] ? 26.0f : 9.0f;
		const float k = 1.0f - std::exp(-step * rate);
		shell.spectrum_display[i] +=
			(target[i] - shell.spectrum_display[i]) * k;
		shell.spectrum_peaks[i] = std::max(shell.spectrum_display[i],
			shell.spectrum_peaks[i] - step * 0.55f);
	}

	// 低频取主题蓝 → 中频青 → 高频紫；主题切换后自动跟着变。
	const float ar = static_cast<float>((kAccent >> 16) & 0xFFu) / 255.0f;
	const float ag = static_cast<float>((kAccent >> 8) & 0xFFu) / 255.0f;
	const float ab = static_cast<float>(kAccent & 0xFFu) / 255.0f;
	struct Rgb { float r, g, b; };
	const Rgb low = { ar, ag, ab };
	const Rgb mid = { 0.24f, 0.85f, 0.78f };
	const Rgb high = { 0.68f, 0.46f, 1.00f };
	auto mix = [](Rgb a, Rgb b, float t) {
		return Rgb{ a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t,
			a.b + (b.b - a.b) * t };
	};
	// HSV → RGB（流光变换用）；h 按 1.0 取模循环。
	auto hsv = [](float h, float sat, float v) -> Rgb
	{
		h -= std::floor(h);
		const float c = v * sat;
		const float x = c * (1.0f - std::fabs(std::fmod(h * 6.0f, 2.0f) - 1.0f));
		const float m = v - c;
		float r = 0.0f, g = 0.0f, b = 0.0f;
		if (h < 1.0f / 6.0f)      { r = c; g = x; }
		else if (h < 2.0f / 6.0f) { r = x; g = c; }
		else if (h < 0.5f)        { g = c; b = x; }
		else if (h < 2.0f / 3.0f) { g = x; b = c; }
		else if (h < 5.0f / 6.0f) { r = x; b = c; }
		else                      { r = c; b = x; }
		return Rgb{ r + m, g + m, b + m };
	};
	const float seconds = shell.spectrum_flow
		? static_cast<float>(SDL_GetTicks() % 1'200'000) / 1000.0f : 0.0f;
	const auto color_at = [&](float t) -> Rgb
	{
		if (shell.spectrum_flow)
		{
			const float hue = std::fmod(
				t * 0.55f + seconds * 0.12f + 0.58f, 1.0f);
			return hsv(hue, 0.82f, 1.0f);
		}
		return t < 0.5f ? mix(low, mid, t * 2.0f)
			: mix(mid, high, (t - 0.5f) * 2.0f);
	};

	const float pad_x = 28.0f;
	const float usable = w - 2.0f * pad_x;
	if (usable <= 1.0f)
		return;
	const std::size_t n = std::min<std::size_t>(kBands,
		static_cast<std::size_t>(std::max(1.0f, usable / 9.0f)));
	const float gap = 3.0f;
	const float bar_w = (usable - gap * static_cast<float>(n - 1)) /
		static_cast<float>(n);
	const float baseline = y + h - 20.0f;
	const float max_h = std::max(8.0f, h - 34.0f);
	const float radius = std::min(bar_w * 0.45f, 3.5f);

	struct Bar
	{
		float bx = 0.0f;
		float by = 0.0f;
		float bar_h = 0.0f;
		float mirror_h = 0.0f;
		float py = 0.0f;
		float band_t = 0.0f;
		bool active = false;
		bool tip = false;
		bool peak = false;
	};
	std::array<Bar, kBands> bars{};
	for (std::size_t i = 0; i < n; ++i)
	{
		// 频段到柱：用 kBands 个频段里等距取样，保证窗口变窄时不丢两端。
		// 中央对称样式：频段按「到中心的距离」取——最低频在正中，向两边
		// 升高。典型音乐能量集中在低中频，拱形自然出现（参考截图样式）。
		float band_t;  // 0=最低频 1=最高频
		if (shell.spectrum_centered)
		{
			const float c = static_cast<float>(n - 1) * 0.5f;
			band_t = std::fabs(static_cast<float>(i) - c) /
				(c > 0.0f ? c : 1.0f);   // 0=中心 1=边缘
		}
		else
		{
			band_t = n > 1 ? static_cast<float>(i) /
				static_cast<float>(n - 1) : 0.0f;
		}
		const std::size_t src = static_cast<std::size_t>(
			band_t * static_cast<float>(kBands - 1) + 0.5f);
		// 轻微 gamma 让中低能量的层次更明显，纯音乐/静音仍归零。
		const float v = std::pow(std::clamp(
			shell.spectrum_display[src], 0.0f, 1.0f), 0.78f);
		Bar& b = bars[i];
		b.band_t = band_t;
		b.bar_h = std::max(3.0f, v * max_h);
		b.bx = x + pad_x + static_cast<float>(i) * (bar_w + gap);
		b.by = baseline - b.bar_h;
		b.active = v > 0.02f;
		b.tip = v > 0.18f;
		const float held = shell.spectrum_peaks[src] -
			shell.spectrum_display[src];
		b.peak = b.active && held > 0.06f;
		b.mirror_h = std::min(b.bar_h * 0.26f, 14.0f);
		if (b.peak)
		{
			const float pv = std::pow(std::clamp(
				shell.spectrum_peaks[src], 0.0f, 1.0f), 0.78f);
			b.py = baseline - std::max(2.0f, pv * max_h) - 5.0f;
		}
	}

	// 基线
	cb->new_path(vg);
	cb->rectangle(vg, x + pad_x, baseline, usable, 1.0f);
	cb->set_source_rgba(vg, 0.60f, 0.66f, 0.78f,
		g_dark_theme ? 0.18f : 0.24f);
	cb->fill(vg);

	// 合批路径：每层（待机柱/主体/倒影/高光/峰值）一次 path + 一次渐变 fill。
	// 旧路径每根柱 1~4 次 fill，响度大的歌会把 GPU 拉到待机时的数倍。
	const bool can_batch = cb->new_pattern_linear &&
		cb->pattern_add_color_stop && cb->set_source;
	if (can_batch)
	{
		const float center = x + pad_x + usable * 0.5f;
		const int halves = shell.spectrum_centered ? 2 : 1;
		for (int half = 0; half < halves; ++half)
		{
			const bool left = shell.spectrum_centered && half == 0;
			const float gx0 = (shell.spectrum_centered && !left)
				? center : (x + pad_x);
			const float gx1 = (shell.spectrum_centered && left)
				? center : (x + pad_x + usable);
			const auto in_half = [&](const Bar& b)
			{
				if (!shell.spectrum_centered)
					return true;
				const float mid = b.bx + bar_w * 0.5f;
				return left ? mid < center : mid >= center;
			};
			const auto fill_layer = [&](auto&& emit, float alpha, bool lighten)
			{
				cb->new_path(vg);
				bool any = false;
				for (std::size_t i = 0; i < n; ++i)
				{
					const Bar& b = bars[i];
					if (in_half(b) && emit(b))
						any = true;
				}
				if (!any)
					return;
				auto* pat = cb->new_pattern_linear(vg, gx0, baseline, gx1, baseline);
				if (!pat)
				{
					const Rgb c = color_at(0.5f);
					cb->set_source_rgba(vg, c.r, c.g, c.b, alpha);
					cb->fill(vg);
					return;
				}
				const auto stop = [&](float o, Rgb c)
				{
					if (lighten)
					{
						c.r += (1.0f - c.r) * 0.28f;
						c.g += (1.0f - c.g) * 0.28f;
						c.b += (1.0f - c.b) * 0.28f;
					}
					cb->pattern_add_color_stop(pat, o, c.r, c.g, c.b, alpha);
				};
				if (shell.spectrum_flow)
				{
					constexpr int kStops = 16;
					for (int s = 0; s < kStops; ++s)
					{
						const float u = static_cast<float>(s) /
							static_cast<float>(kStops - 1);
						const float t = shell.spectrum_centered
							? (left ? 1.0f - u : u) : u;
						stop(u, color_at(t));
					}
				}
				else if (shell.spectrum_centered)
				{
					if (left)
					{
						stop(0.0f, high);
						stop(0.5f, mid);
						stop(1.0f, low);
					}
					else
					{
						stop(0.0f, low);
						stop(0.5f, mid);
						stop(1.0f, high);
					}
				}
				else
				{
					stop(0.0f, low);
					stop(0.5f, mid);
					stop(1.0f, high);
				}
				cb->set_source(vg, pat);
				cb->fill(vg);
			};

			fill_layer([&](const Bar& b)
			{
				if (b.active)
					return false;
				cb->rounded_rectangle(vg, b.bx, b.by, bar_w, b.bar_h, radius);
				return true;
			}, 0.20f, false);
			fill_layer([&](const Bar& b)
			{
				if (!b.active)
					return false;
				cb->rounded_rectangle(vg, b.bx, b.by, bar_w, b.bar_h, radius);
				return true;
			}, 0.92f, false);
			fill_layer([&](const Bar& b)
			{
				if (!b.active)
					return false;
				cb->rectangle(vg, b.bx, baseline + 4.0f, bar_w, b.mirror_h);
				return true;
			}, 0.10f, false);
			fill_layer([&](const Bar& b)
			{
				if (!b.tip)
					return false;
				const float tip_h = std::min(3.5f, b.bar_h);
				cb->rounded_rectangle(vg, b.bx, b.by, bar_w, tip_h,
					std::min(radius, tip_h * 0.5f));
				return true;
			}, 0.95f, true);
			fill_layer([&](const Bar& b)
			{
				if (!b.peak)
					return false;
				cb->rounded_rectangle(vg, b.bx, b.py, bar_w, 2.5f, 1.0f);
				return true;
			}, 0.55f, false);
		}
		return;
	}

	// 后端不支持渐变时保留逐柱绘制。
	for (std::size_t i = 0; i < n; ++i)
	{
		const Bar& b = bars[i];
		const Rgb col = color_at(b.band_t);
		cb->new_path(vg);
		cb->rounded_rectangle(vg, b.bx, b.by, bar_w, b.bar_h, radius);
		cb->set_source_rgba(vg, col.r, col.g, col.b,
			b.active ? 0.92f : 0.20f);
		cb->fill(vg);
		if (!b.active)
			continue;
		if (b.tip)
		{
			const float tip_h = std::min(3.5f, b.bar_h);
			cb->new_path(vg);
			cb->rounded_rectangle(vg, b.bx, b.by, bar_w, tip_h,
				std::min(radius, tip_h * 0.5f));
			cb->set_source_rgba(vg,
				col.r + (1.0f - col.r) * 0.28f,
				col.g + (1.0f - col.g) * 0.28f,
				col.b + (1.0f - col.b) * 0.28f, 0.95f);
			cb->fill(vg);
		}
		if (b.peak)
		{
			cb->new_path(vg);
			cb->rounded_rectangle(vg, b.bx, b.py, bar_w, 2.5f, 1.0f);
			cb->set_source_rgba(vg, col.r, col.g, col.b, 0.55f);
			cb->fill(vg);
		}
		cb->new_path(vg);
		cb->rectangle(vg, b.bx, baseline + 4.0f, bar_w, b.mirror_h);
		cb->set_source_rgba(vg, col.r, col.g, col.b, 0.10f);
		cb->fill(vg);
	}
}

// 歌词页背景：当前封面放大铺满舞台（256px 缩略图拉伸天然柔化，近似模糊带），
// 再盖一层主题底色压低存在感，保证歌词与唱片信息可读。无封面时只剩底色。
void draw_lyrics_backdrop(vgui_widget* widget, ovg_ctx_cb* cb, rvg_t* vg,
	float x, float y, float w, float h, float dt, void* user)
{
	(void)dt;
	if (!cb || !vg || !widget || w <= 1.0f || h <= 1.0f)
		return;
	auto* shell = static_cast<Shell*>(user);
	if (!shell)
		return;
	if (vgui_texture* tex = cover_texture(*shell, shell->shown_lyrics_cover))
	{
		vgui_custom_draw_texture_fit(widget, cb, vg, tex, x, y, w, h,
			VGUI_IMAGE_FIT_COVER, static_cast<vgui_color>(0xFFFFFFFFu));
	}
	const vgui_color veil = pick(0x990A0E16u, 0xB3F4F6FAu);
	cb->new_path(vg);
	cb->rectangle(vg, x, y, w, h);
	cb->set_source_rgba(vg,
		static_cast<float>((veil >> 16) & 0xFFu) / 255.0f,
		static_cast<float>((veil >> 8) & 0xFFu) / 255.0f,
		static_cast<float>(veil & 0xFFu) / 255.0f,
		static_cast<float>((veil >> 24) & 0xFFu) / 255.0f);
	cb->fill(vg);
}

void build_lyrics_layout(vgui_context* ui, Shell& shell)
{
	vgui_widget* root = vgui_root(ui);

	// 顶部：左上角返回箭头（用户要求的入口）+ 快捷键提示。
	vgui_widget* header = vgui_widget_add(root, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(header, VGUI_LAYOUT_ROW);
	vgui_widget_set_align_items(header, VGUI_ALIGN_CENTER);
	vgui_widget_set_size(header, 0.0f, 64.0f);
	vgui_widget_set_padding(header, 24.0f, 0.0f, 28.0f, 0.0f);
	vgui_widget_set_gap(header, 12.0f);
	vgui_widget_set_background(header, kPlayerBar);

	IconButton back = add_icon_button(header, shell.icon_back,
		38.0f, 38.0f, 20.0f, pick(0xFF232C3E, 0xFFE4EBF8), kText, 10.0f);
	vgui_widget_set_cursor(back.box, VGUI_CURSOR_HAND);
	vgui_widget_on_event(back.box, on_lyrics_back_click, &shell);
	add_label(header, "返回主界面", 14.0f, kText);
	vgui_widget* spacer = vgui_widget_add(header, VGUI_PANEL, nullptr);
	vgui_widget_set_grow(spacer, 1.0f);
	make_flat(spacer);
	vgui_widget_set_input_enabled(spacer, 0);
	add_label(header, "Esc / L 返回", 12.0f, kMuted);

	// 舞台改绝对布局：底层是封面背景（draw_lyrics_backdrop），左右两栏按锚点
	// 定位。原 ROW 的内边距（左48/上12/右48/下26）与左栏宽300、栏间距56
	// 原样保留在锚点里。
	vgui_widget* stage = vgui_widget_add(root, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(stage, VGUI_LAYOUT_ABSOLUTE);
	vgui_widget_set_grow(stage, 1.0f);
	vgui_widget_set_padding(stage, 0.0f, 0.0f, 0.0f, 0.0f);
	vgui_widget_set_background(stage, kBackground);
	vgui_widget* backdrop = vgui_widget_add(stage, VGUI_CUSTOM, nullptr);
	vgui_widget_set_anchor(backdrop, VGUI_ANCHOR_STRETCH, VGUI_ANCHOR_STRETCH, 0.0f, 0.0f, 0);
	vgui_widget_set_background(backdrop, kTransparent);
	vgui_widget_set_border(backdrop, kTransparent, 0.0f);
	vgui_widget_set_input_enabled(backdrop, 0);
	vgui_custom_set_draw(backdrop, draw_lyrics_backdrop, &shell);
	vgui_custom_set_clip_content(backdrop, 1);
	shell.lyrics_backdrop = backdrop;

	// 左侧：唱片封面 + 曲目信息。
	vgui_widget* left = vgui_widget_add(stage, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(left, VGUI_LAYOUT_COLUMN);
	vgui_widget_set_align_items(left, VGUI_ALIGN_CENTER);
	vgui_widget_set_justify(left, VGUI_JUSTIFY_CENTER);
	vgui_widget_set_size(left, 300.0f, 0.0f);
	vgui_widget_set_pos(left, 48.0f, 12.0f);
	vgui_widget_set_anchor(left, VGUI_ANCHOR_START, VGUI_ANCHOR_STRETCH, 0.0f, 26.0f, 0);
	vgui_widget_set_gap(left, 8.0f);
	make_flat(left);
	vgui_widget* top_flex = vgui_widget_add(left, VGUI_PANEL, nullptr);
	vgui_widget_set_grow(top_flex, 1.0f);
	make_flat(top_flex);

	// 封面容器为绝对布局面板：底层是自绘的频谱放射环（draw_cover_ring），
	// 220px 封面图与音符占位居中锚定在环之上（CUSTOM 控件本身不绘制子控件，
	// 所以环必须是独立子层、不能当容器）。
	vgui_widget* cover_box = vgui_widget_add(left, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(cover_box, VGUI_LAYOUT_ABSOLUTE);
	vgui_widget_set_size(cover_box, 300.0f, 300.0f);
	vgui_widget_set_background(cover_box, kTransparent);
	vgui_widget_set_border(cover_box, kTransparent, 0.0f);
	make_flat(cover_box);
	vgui_widget* ring = vgui_widget_add(cover_box, VGUI_CUSTOM, nullptr);
	vgui_widget_set_anchor(ring, VGUI_ANCHOR_STRETCH, VGUI_ANCHOR_STRETCH, 0.0f, 0.0f, 0);
	vgui_widget_set_size(ring, 300.0f, 300.0f);
	vgui_widget_set_background(ring, kTransparent);
	vgui_widget_set_border(ring, kTransparent, 0.0f);
	vgui_widget_set_input_enabled(ring, 0);
	shell.lyrics_cover_ring = ring;
	vgui_custom_set_draw(ring, draw_cover_ring, &shell);
	vgui_custom_set_clip_content(ring, 1);
	shell.lyrics_cover = vgui_widget_add(cover_box, VGUI_IMAGE, nullptr);
	// 初始按「无封面」画：音符用文本渲染（字体矢量，任意尺寸锐利），
	// 字号 = 封面矩形（220px）的一半；有真实封面时文本隐藏、图片铺满。
	// 可见性由 update_lyrics 按封面有无切换（隐藏控件不占布局空间）。
	vgui_widget_set_size(shell.lyrics_cover, 220.0f, 220.0f);
	vgui_widget_set_anchor(shell.lyrics_cover, VGUI_ANCHOR_CENTER, VGUI_ANCHOR_CENTER, 0.0f, 0.0f, 0);
	shell.lyrics_note = add_label(cover_box, "♪", round(220.0f / 2.0f), kAccent);
	vgui_widget_set_anchor(shell.lyrics_note, VGUI_ANCHOR_CENTER, VGUI_ANCHOR_CENTER, 0.0f, 0.0f, 0);
	vgui_widget_set_input_enabled(shell.lyrics_note, 0);
	vgui_widget_set_visible(shell.lyrics_cover, 0);
	vgui_widget_set_rounding(shell.lyrics_cover, 20.0f);
	vgui_image_set_texture(shell.lyrics_cover, shell.cover_placeholder);
	vgui_image_set_tint(shell.lyrics_cover, kAccent);
	vgui_image_set_fit(shell.lyrics_cover, VGUI_IMAGE_FIT_CONTAIN);
	vgui_widget_set_border(shell.lyrics_cover, kTransparent, 0.0f);
	vgui_widget_set_input_enabled(shell.lyrics_cover, 0);
	shell.shown_lyrics_cover.clear();

	shell.lyrics_title = add_label(left, "未在播放", 23.0f, kText);
	vgui_widget_set_max_size(shell.lyrics_title, 300.0f, 0.0f);
	vgui_widget_set_text_align(shell.lyrics_title, 0.5f, 0.5f);
	shell.lyrics_artist = add_label(left, "未知艺术家", 15.0f, kMuted);
	vgui_widget_set_max_size(shell.lyrics_artist, 300.0f, 0.0f);
	vgui_widget_set_text_align(shell.lyrics_artist, 0.5f, 0.5f);
	shell.lyrics_album = add_label(left, "", 13.0f, kMuted);
	vgui_widget_set_max_size(shell.lyrics_album, 300.0f, 0.0f);
	vgui_widget_set_text_align(shell.lyrics_album, 0.5f, 0.5f);
	shell.lyrics_source = add_label(left, "", 12.0f, kMuted);
	vgui_widget_set_max_size(shell.lyrics_source, 300.0f, 0.0f);
	vgui_widget_set_text_align(shell.lyrics_source, 0.5f, 0.5f);
	shell.lyrics_action = add_label(left, "", 12.0f, kMuted);
	// 歌词时间校准行：滑杆整体挪动高亮/逐字进度/点击跳转，正值 = 歌词提前
	// （与 LRC [offset:] 同口径）；偏移随会话保存，重启后由 create 恢复。
	{
		vgui_widget* offset_row = vgui_widget_add(left, VGUI_PANEL, nullptr);
		vgui_widget_set_layout(offset_row, VGUI_LAYOUT_ROW);
		vgui_widget_set_align_items(offset_row, VGUI_ALIGN_CENTER);
		vgui_widget_set_size(offset_row, 300.0f, 30.0f);
		vgui_widget_set_gap(offset_row, 8.0f);
		make_flat(offset_row);
		add_label(offset_row, "歌词偏移", 12.0f, kMuted);
		shell.lyrics_offset_slider = vgui_widget_add(offset_row, VGUI_SLIDER, nullptr);
		vgui_widget_set_grow(shell.lyrics_offset_slider, 1.0f);
		vgui_widget_set_range(shell.lyrics_offset_slider, -2000.0f, 2000.0f);
		vgui_widget_set_step(shell.lyrics_offset_slider, 50.0f);
		vgui_widget_set_value(shell.lyrics_offset_slider,
			static_cast<float>(shell.lyrics_offset_ms));
		vgui_widget_set_accent(shell.lyrics_offset_slider, kAccent);
		vgui_widget_on_value(shell.lyrics_offset_slider, on_lyrics_offset_value, &shell);
		shell.shown_lyrics_offset = format_lyrics_offset(shell.lyrics_offset_ms);
		add_value_label(offset_row, &shell.shown_lyrics_offset, 64.0f);
		vgui_widget* offset_reset = add_link_button(offset_row, "重置",
			on_lyrics_offset_reset, &shell);
		vgui_widget_set_size(offset_reset, 44.0f, 28.0f);
	}
	vgui_widget* bottom_flex = vgui_widget_add(left, VGUI_PANEL, nullptr);
	vgui_widget_set_grow(bottom_flex, 1.0f);
	make_flat(bottom_flex);

	// 右侧：可滚动歌词，当前行由 update_lyrics 平滑推到中线。
	vgui_widget* right = vgui_widget_add(stage, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(right, VGUI_LAYOUT_COLUMN);
	vgui_widget_set_align_items(right, VGUI_ALIGN_STRETCH);
	vgui_widget_set_grow(right, 1.0f);
	// 绝对布局下的定位：左缘 = 48 + 左栏300 + 间距56，右缘留 48，下留 26。
	vgui_widget_set_pos(right, 404.0f, 12.0f);
	vgui_widget_set_anchor(right, VGUI_ANCHOR_STRETCH, VGUI_ANCHOR_STRETCH, 48.0f, 26.0f, 0);
	make_flat(right);

	shell.lyrics_scroll = vgui_widget_add(right, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(shell.lyrics_scroll, VGUI_LAYOUT_COLUMN);
	vgui_widget_set_align_items(shell.lyrics_scroll, VGUI_ALIGN_STRETCH);
	vgui_widget_set_grow(shell.lyrics_scroll, 1.0f);
	vgui_widget_set_gap(shell.lyrics_scroll, 0.0f);
	make_flat(shell.lyrics_scroll);
	vgui_panel_set_scrollable(shell.lyrics_scroll, 0, 1);
	vgui_panel_set_scrollbar_size(shell.lyrics_scroll, 0.0f, 0.5f, 0.0f);
	vgui_panel_set_scroll_listener(shell.lyrics_scroll, on_lyrics_scroll, &shell);

	shell.lyrics_hint = vgui_widget_add(right, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(shell.lyrics_hint, VGUI_LAYOUT_COLUMN);
	vgui_widget_set_align_items(shell.lyrics_hint, VGUI_ALIGN_CENTER);
	vgui_widget_set_justify(shell.lyrics_hint, VGUI_JUSTIFY_CENTER);
	vgui_widget_set_grow(shell.lyrics_hint, 1.0f);
	vgui_widget_set_gap(shell.lyrics_hint, 12.0f);
	make_flat(shell.lyrics_hint);
	vgui_widget* h1 = add_label(shell.lyrics_hint, "暂无歌词", 24.0f, kText);
	vgui_widget_set_text_align(h1, 0.5f, 0.5f);
	vgui_widget* h2 = add_label(shell.lyrics_hint,
		"把与歌曲同名的 .lrc 或 .krc 放在音频同目录即可显示",
		14.0f, kMuted);
	vgui_widget_set_text_align(h2, 0.5f, 0.5f);
	vgui_widget* h3 = add_label(shell.lyrics_hint,
		"支持普通 LRC、增强 LRC 与 KRC 逐字歌词",
		12.0f, kMuted);
	vgui_widget_set_text_align(h3, 0.5f, 0.5f);
	vgui_widget_set_visible(shell.lyrics_hint, 0);

	// 底部全宽频谱条（真实 FFT）。放在 stage 与播放栏之间，不占歌词
	// 滚动区，也不拦截鼠标事件。高度从 96 收到 64：腾给左栏的偏移校准行
	//（左栏原本已填满舞台，再塞一行会被频谱条盖住）。
	shell.spectrum_widget = vgui_widget_add(root, VGUI_CUSTOM, nullptr);
	vgui_widget_set_size(shell.spectrum_widget, 0.0f, 64.0f);
	vgui_widget_set_background(shell.spectrum_widget, kTransparent);
	vgui_widget_set_border(shell.spectrum_widget, kTransparent, 0.0f);
	vgui_widget_set_input_enabled(shell.spectrum_widget, 0);
	vgui_custom_set_draw(shell.spectrum_widget, draw_spectrum, &shell);
	vgui_custom_set_clip_content(shell.spectrum_widget, 1);

	// 播放控制始终保留，refresh_player 的所有控件引用因此依旧有效。
	build_player_bar(ui, shell);
	shell.lyrics_view_h = 0.0f;
	shell.lyrics_rows_dirty = true;
	shell.lyrics_active = music::library::Lyrics::npos;
	shell.lyrics_scroll_current = 0.0f;
	shell.lyrics_follow_at = 0;
}

void build_layout(vgui_context* ui, Shell& shell)
{
	vgui_widget* root = vgui_root(ui);
	vgui_widget_set_layout(root, VGUI_LAYOUT_COLUMN);
	vgui_widget_set_align_items(root, VGUI_ALIGN_STRETCH);
	vgui_widget_set_gap(root, 0.0f);
	vgui_widget_set_background(root, kBackground);

	// 歌词页是另一套骨架（无顶栏/侧栏），单独走一条构建路径；
	// shell.content 保持 nullptr，避免 pending_content_rebuild 去清一个
	// 并不存在的控件（那样会连带销毁歌词行）。
	if (shell.current_page == Page::Lyrics)
	{
		build_lyrics_layout(ui, shell);
		return;
	}

	build_top_bar(ui, shell);

	vgui_widget* body = vgui_widget_add(root, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(body, VGUI_LAYOUT_ROW);
	vgui_widget_set_align_items(body, VGUI_ALIGN_STRETCH);
	vgui_widget_set_grow(body, 1.0f);
	vgui_widget_set_gap(body, 0.0f);
	build_sidebar_into(body, shell);

	vgui_widget* content = vgui_widget_add(body, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(content, VGUI_LAYOUT_COLUMN);
	vgui_widget_set_align_items(content, VGUI_ALIGN_STRETCH);
	vgui_widget_set_grow(content, 1.0f);
	vgui_widget_set_padding(content, kContentPad, 24.0f, kContentPad, 24.0f);
	vgui_widget_set_gap(content, 16.0f);
	vgui_widget_set_background(content, kBackground);
	// 首页内容（4 张卡片 + 6 行表格）在 760px 高的窗口里会超出可视区，
	// 纵向滚动避免最后几行被播放栏截断。歌曲/队列页靠内部列表滚动，
	// 内容高度不会超出，这个开关对它们没有副作用。
	vgui_panel_set_scrollable(content, 0, 1);
	shell.content = content;

	build_player_bar(ui, shell);

	set_active_nav(shell);
	rebuild_content(shell);
}

// 重建前清空所有控件引用与显示缓存：旧控件即将销毁，任何残留指针都会被
// refresh_player 访问到；缓存不清空则 set_text 会判定"没变化"而跳过写入，
// 新控件就会显示为空白。
void reset_ui_refs(Shell& shell)
{
	shell.play_button = nullptr;
	shell.play_icon = nullptr;
	shell.shuffle_icon = nullptr;
	shell.repeat_icon = nullptr;
	shell.now_playing = nullptr;
	shell.status = nullptr;
	shell.seek = nullptr;
	shell.player_bar = {};
	shell.seek_button = 0;
	shell.slider_playback_id = 0;
	shell.time_cur = nullptr;
	shell.time_total = nullptr;
	shell.volume = nullptr;
	shell.volume_icon = nullptr;
	shell.prev_button = nullptr;
	shell.next_button = nullptr;
	shell.shuffle_button = nullptr;
	shell.repeat_button = nullptr;
	shell.repeat_badge = nullptr;
	shell.content = nullptr;
	reset_search_refs(shell);
	shell.player_cover = nullptr;
	shell.player_note = nullptr;
	shell.desktop_lyrics_button = nullptr;
	shell.desktop_lyrics_icon = nullptr;
	for (NavRow& r : shell.nav_rows)
	{
		r.row = nullptr;
		r.icon = nullptr;
		r.label = nullptr;
		r.active = false;
	}
	shell.extra_rows.clear();
	for (auto*& w : shell.midi_family_buttons)
		w = nullptr;
	for (auto*& w : shell.midi_scale_buttons)
		w = nullptr;
	for (auto*& w : shell.midi_param_sliders)
		w = nullptr;
	for (auto*& w : shell.midi_param_labels)
		w = nullptr;
	shell.midi_a4_label = nullptr;
	shell.midi_gain_label = nullptr;
	shell.empty_card = nullptr;
	shell.queue_panel = nullptr;
	shell.queue_count = nullptr;
	shell.song_list = nullptr;
	shell.queue_history_panel = nullptr;
	shell.queue_history_list = nullptr;
	shell.queue_history_label = nullptr;
	shell.shown_history_valid = false;
	shell.page_fade_start = 0;
	shell.next_up = nullptr;
	shell.playlist_list = nullptr;
	shell.playlist_tracks = nullptr;
	shell.playlist_name = nullptr;

	// 歌词页整棵树一起销毁：控件指针与行载荷必须全部失效，下一帧由
	// update_lyrics 按 lyrics_rows_dirty 重新铺行。
	shell.lyrics_scroll = nullptr;
	shell.lyrics_top_pad = nullptr;
	shell.lyrics_bottom_pad = nullptr;
	shell.lyrics_hint = nullptr;
	shell.lyrics_cover = nullptr;
	shell.lyrics_backdrop = nullptr;
	shell.lyrics_offset_slider = nullptr;
	shell.lyrics_cover_ring = nullptr;
	shell.lyrics_note = nullptr;
	shell.spectrum_widget = nullptr;
	shell.speed_button = nullptr;
	shell.speed_label = nullptr;
	shell.mini_button = nullptr;
	shell.lyrics_title = nullptr;
	shell.lyrics_artist = nullptr;
	shell.lyrics_album = nullptr;
	shell.lyrics_source = nullptr;
	shell.lyrics_action = nullptr;
	shell.lyrics_labels.clear();
	shell.lyrics_rows.clear();
	shell.lyrics_targets.clear();
	shell.lyrics_rows_dirty = true;
	shell.lyrics_active = music::library::Lyrics::npos;
	shell.lyrics_leading = true;
	shell.lyrics_view_h = 0.0f;
	shell.lyrics_scroll_current = 0.0f;
	shell.lyrics_follow_at = 0;
	shell.shown_lyrics_title.clear();
	shell.shown_lyrics_artist.clear();
	shell.shown_lyrics_album.clear();
	shell.shown_lyrics_source.clear();
	shell.shown_lyrics_cover.clear();

	// 菜单不在 root 下，vgui_widget_clear(root) 不会回收它。
	if (shell.track_menu)
	{
		vgui_menu_close(shell.track_menu);
		vgui_widget_destroy(shell.track_menu);
		shell.track_menu = nullptr;
	}

	shell.shown_title.clear();
	shell.shown_cover.clear();
	shell.shown_status.clear();
	shell.shown_time_cur.clear();
	shell.shown_time_total.clear();
	shell.shown_queue_count.clear();
	shell.shown_next_up.clear();
	shell.shown_play_icon = -1;
	shell.shown_queue_revision = static_cast<std::uint64_t>(-1);
	shell.shown_current = music::playback::PlayQueue::npos;
	shell.slider_duration_ms = -1.0;
	shell.sleep_time_label = nullptr;
	shell.shown_sleep_text.clear();
	// 设置页滚动位置：整树重建（切主题等）同样会销毁内容区，取值必须在
	// 随后的 vgui_widget_clear 之前。rebuild_content 开头的同名捕获只覆盖
	// 「内容区级重建」（此时面板还活着）；整树重建走到那里时面板已释放，
	// 读它就是悬垂指针（设置页切主题崩溃实测）。取完置空，两处互不重复生效。
	if (shell.current_page == Page::Settings && shell.settings_scroll)
	{
		float sx = 0.0f, sy = 0.0f;
		vgui_panel_get_scroll(shell.settings_scroll, &sx, &sy);
		shell.settings_scroll_y = sy;
	}
	shell.settings_scroll = nullptr;
}

// 清空 vgui root 后按当前调色板重建整个界面，再恢复开关态。
// 当前页由 build_layout → set_active_nav / rebuild_content 复用 shell.current_page。
void rebuild_ui(Shell& shell)
{
	vgui_context* ui = shell.ui;
	if (!ui)
		return;
	apply_theme(ui);
	apply_animation_speed(shell);   // 主题重设样式后恢复「减少动画」偏好
	reset_ui_refs(shell);
	vgui_widget_clear(vgui_root(ui));
	build_layout(ui, shell);
	if (shell.shuffle_on)
		style_toggle(shell.shuffle_button, shell.shuffle_icon, true);
	if (shell.repeat_mode != music::playback::RepeatMode::Off)
		style_repeat(shell);
	// 音量滑块是新建控件（默认 80%），要把真实音量/静音态同步回来。
	// set_value 会触发 on_volume_value 并清掉 muted，之后再复原静音标记。
	if (shell.volume && shell.audio)
	{
		const bool was_muted = shell.muted;
		const float before = shell.volume_before_mute;
		const float actual = shell.audio->snapshot().volume;
		vgui_widget_set_value(shell.volume,
			(was_muted ? 0.0f : actual) * 100.0f);
		if (was_muted)
		{
			shell.muted = true;
			shell.volume_before_mute = before;
			shell.audio->set_volume(0.0f);
		}
	}
	update_volume_icon(shell);
}

// 启动恢复：队列 / 当前曲目 / 进度 / 音量 / 播放模式。
// 默认不自动出声——按播放键（或空格）从上次位置继续，避免启动即扰民。
void restore_session(Shell& shell)
{
	const auto& s = shell.store.session();
	if (s.queue.empty())
		return;
	for (const auto& path : s.queue)
		shell.queue.add(path);
	const std::size_t cur = s.current_index >= 0 &&
		static_cast<std::size_t>(s.current_index) < shell.queue.size()
		? static_cast<std::size_t>(s.current_index) : 0;
	shell.queue.set_current(cur);
	shell.shuffle_on = s.shuffle;
	shell.repeat_mode = s.repeat;
	if (shell.shuffle_on)
		shell.queue.reset_shuffle();

	const float volume = std::clamp(s.volume, 0.0f, 1.0f);
	// set_value 会触发 on_volume_value（顺带清掉 muted 标记），所以先同步滑块，
	// 再落定静音状态与实际输出音量。静音时滑块显示 0，与 toggle_mute 一致。
	if (shell.volume)
		vgui_widget_set_value(shell.volume, s.muted ? 0.0f : volume * 100.0f);
	shell.muted = s.muted;
	shell.volume_before_mute = volume;
	if (shell.audio)
		shell.audio->set_volume(s.muted ? 0.0f : volume);
	update_volume_icon(shell);
	if (shell.shuffle_on)
		style_toggle(shell.shuffle_button, shell.shuffle_icon, true);
	if (shell.repeat_mode != music::playback::RepeatMode::Off)
		style_repeat(shell);

	shell.resume_seek_ms = s.position_ms;
	shell.resume_seek_armed = false;
	show_notice(shell, TZ("已恢复上次队列（") +
		std::to_string(s.queue.size()) + TZ(" 首），按播放继续"), 5000);
}

} // namespace

struct VguiHost::Impl {
#ifdef _WIN32
	HWND hotkey_hwnd = nullptr;   // 全局快捷键注册用的主窗口句柄
	int pending_hotkey = 0;       // WM_HOTKEY id（消息钩子置位，帧循环消费）
	ITaskbarList3* taskbar_list = nullptr;
	HICON thumb_icons[3] = {};    // 上一首 / 播放(或暂停) / 下一首
	HICON thumb_pause_icon = nullptr;
	bool thumb_playing_shown = false;
#endif
	app_mgr* app = nullptr;
	SDL_Tray* tray = nullptr;
	bool pending_hide_to_tray = false;  // 钩子拦下 SC_MINIMIZE 后置位，帧循环消费
	bool pending_show_main = false;     // 单实例转交文件等：请求把主窗口带回前台
	bool hidden_in_tray = false;        // 主窗口当前隐藏在系统托盘里
	// 主窗口按需渲染：最近一次成功提交的时刻（播放中限 30fps），以及
	// 冒烟测试强制逐帧绘制的开关（保持“渲染 N 帧”的原语义）。
	Uint64 last_main_render_ms = 0;
	bool smoke_render_all = false;
	// 托盘菜单项回调载荷（命令编号 + Impl 自我指针）。SDL 回调只有一个
	// userdata 槽，两个值必须合一；之前把同一个指针同时当 Impl* 和 int*
	// 解引用，点击托盘菜单即未定义行为（顺带修掉）。
	struct TrayCmd { Impl* self; int cmd; };
	std::vector<std::unique_ptr<TrayCmd>> tray_targets;

	// SMTC：首次真实运行时注册到系统媒体面板；逐条执行面板/媒体键命令。
	// 每帧与最小化路径都会调用。
	void smtc_tick()
	{
		Shell& shell = this->shell;
		if (!shell.smtc_ready && shell.persist_enabled && window &&
			window->window)
		{
			void* hwnd = SDL_GetPointerProperty(
				SDL_GetWindowProperties(window->window),
				SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr);
			shell.smtc_ready = shell.smtc.init(hwnd);
		}
		vgui_event ev{};
		ev.type = VGUI_EVENT_CLICK;
		for (;;)
		{
			const int cmd = shell.smtc.pop_command();
			if (cmd == 0)
				break;
			switch (cmd)
			{
			case 1:   // 播放
			{
				const auto st = audio.snapshot();
				if (st.state == music::audio::PlayerState::Paused)
					audio.resume();
				else if (st.state != music::audio::PlayerState::Playing &&
					!shell.queue.empty())
					play_queue_index(shell, shell.queue.current_index());
				break;
			}
			case 2: audio.pause(); break;
			case 3: audio.stop(); break;
			case 4: on_next_click(nullptr, &ev, &shell); break;
			case 5: on_prev_click(nullptr, &ev, &shell); break;
			default: break;
			}
		}
	}

	// 把主窗口从托盘隐藏/最小化带回前台（显示 + 置前）。
	void show_main_window()
	{
		if (!window || !window->window)
			return;
		if (hidden_in_tray)
		{
			hidden_in_tray = false;
			SDL_ShowWindow(window->window);
		}
		SDL_RaiseWindow(window->window);
	}

	// 托盘菜单命令（SDL_tray 回调在主线程触发）：
	// 0=播放/暂停 1=上一首 2=下一首 3=显示主窗口 4=退出
	void handle_tray_command(int cmd)
	{
		switch (cmd)
		{
		case 0:
			audio.toggle_pause();
			break;
		case 1:
		case 2:
		{
			vgui_event ev{};
			ev.type = VGUI_EVENT_CLICK;
			(cmd == 1 ? on_prev_click : on_next_click)(nullptr, &ev, &shell);
			break;
		}
		case 3:
			show_main_window();
			break;
		case 4:
			running = false;   // 正常退出路径：destroy 会落盘播放现场
			break;
		default:
			break;
		}
	}
	font_familys_t* fonts = nullptr;
	ovg_ctx_cb* commands = nullptr;
	rvg_t* canvas = nullptr;
	std::unique_ptr<DesktopLyrics> desktop_lyrics;
	os_window* window = nullptr;
	vgui_context* ui = nullptr;
	Shell shell;
	music::audio::AudioEngine audio;
	int width = 0;
	int height = 0;
	bool running = false;
	bool created = false;          // create() 成功才算真实会话，失败时不写数据文件

	~Impl() { destroy(); }

	static int on_key(vgui_context* ctx, int key, int down, int mods, void* user)
	{
		(void)ctx;
		auto* self = static_cast<Impl*>(user);
		if (!self || !down)
			return 0;

		// 全局快捷键录制中：下一次按键决定组合（Esc 取消），吞掉这次按键。
		if (self->shell.hotkey_capture_action >= 0)
		{
			Shell& shell = self->shell;
			const int action = shell.hotkey_capture_action;
			if (key == VGUI_KEY_ESCAPE)
			{
				shell.hotkey_capture_action = -1;
				show_notice(shell, "已取消快捷键录制", 1500);
				shell.pending_content_rebuild = true;
				return 1;
			}
			const int vk = hotkey_vk_from_key(key);
			if (vk != 0)
			{
				int chord_mods = 0;
				if (mods & VGUI_MOD_CTRL) chord_mods |= 2;
				if (mods & VGUI_MOD_ALT) chord_mods |= 1;
				if (mods & VGUI_MOD_SHIFT) chord_mods |= 4;
				if (mods & VGUI_MOD_GUI) chord_mods |= 8;
				if (chord_mods == 0)
				{
					show_notice(shell, TZ("需要至少一个修饰键（Ctrl/Alt/Shift/Win）"), 2500);
					return 1;
				}
				shell.store.set_hotkey(action, music::playback::HotkeyChord{ chord_mods, vk });
				persist_now(shell);
				shell.hotkey_capture_action = -1;
				self->apply_global_hotkeys();
				show_notice(shell, TZ("全局快捷键已保存：") +
					hotkey_chord_text(shell.store.hotkeys()[static_cast<std::size_t>(action)]), 2500);
				shell.pending_content_rebuild = true;
			}
			return 1;
		}

		if ((mods & VGUI_MOD_CTRL) && (key == 'O' || key == 'o'))
		{
			pick_audio_file(self->shell);
			return 1;
		}
		if ((mods & VGUI_MOD_CTRL) && (key == 'F' || key == 'f'))
		{
			// 搜索框在歌曲页：别的页按 Ctrl+F 先跳过去，等页面建好再聚焦。
			if (self->shell.current_page == Page::Songs)
			{
				if (self->ui && self->shell.search_edit)
					vgui_set_focus(self->ui, self->shell.search_edit);
			}
			else
			{
				self->shell.focus_search_after_build = true;
				switch_page(self->shell, Page::Songs);
			}
			return 1;
		}
		if ((mods & VGUI_MOD_CTRL) && (key == 'T' || key == 't'))
		{
			toggle_theme(self->shell);
			return 1;
		}
		if ((mods & VGUI_MOD_CTRL) && (key == 'Q' || key == 'q'))
		{
			self->running = false;
			return 1;
		}
		if ((mods & VGUI_MOD_CTRL) && (mods & VGUI_MOD_SHIFT) &&
			(key == 'L' || key == 'l'))
		{
			// Ctrl+Shift+L：桌面歌词开关；Ctrl+L 仍是定位当前曲目。
			apply_desktop_lyrics(self->shell, !self->shell.desktop_lyrics_on);
			return 1;
		}
		if ((mods & VGUI_MOD_CTRL) && (key == 'L' || key == 'l'))
		{
			locate_current(self->shell);
			return 1;
		}
		if ((mods & VGUI_MOD_CTRL) && (key == 'Z' || key == 'z'))
		{
			undo_last(self->shell);
			return 1;
		}
		if (key == VGUI_KEY_ENTER && self->shell.search_pending_at != 0)
		{
			apply_search(self->shell);   // 回车立即出结果，不用等防抖
			return 1;
		}
		if (key == VGUI_KEY_ESCAPE &&
			self->shell.current_page == Page::Lyrics)
		{
			leave_lyrics(self->shell);
			return 1;
		}
		if (key == VGUI_KEY_ESCAPE)
		{
			clear_search_or_selection(self->shell);
			return 1;
		}

		// ---- 播放控制快捷键（M2 验收：键盘可完成播放/切歌/音量/进度）----
		// 焦点在输入框、滑块或按钮上时，vgui 会让控件先消费这些键，
		// 事件不会走到这里，因此不会与输入/拖动冲突。
		const bool ctrl = (mods & VGUI_MOD_CTRL) != 0;
		const bool alt = (mods & VGUI_MOD_ALT) != 0;
		if (alt && !ctrl && (key == 'a' || key == 'A'))
		{
			ab_set_point(self->shell, false);
			return 1;
		}
		if (alt && !ctrl && (key == 'b' || key == 'B'))
		{
			ab_set_point(self->shell, true);
			return 1;
		}
		if (alt && !ctrl && (key == 'x' || key == 'X'))
		{
			if (self->shell.ab_a_ms >= 0.0)
				show_notice(self->shell, "A-B 循环已清除", 1500);
			ab_clear(self->shell);
			return 1;
		}
		if (!ctrl && !alt && (key == '[' || key == ']'))
		{
			cycle_playback_speed(self->shell, key == ']' ? 1 : -1);
			return 1;
		}
		if (!ctrl && (key == 'l' || key == 'L' || key == VGUI_KEY_F11))
		{
			// L / F11 是歌词页开关；Ctrl+L 仍是「定位当前曲目」。
			if (self->shell.current_page == Page::Lyrics)
				leave_lyrics(self->shell);
			else
				enter_lyrics(self->shell);
			return 1;
		}
		if (!ctrl && key == ' ')
		{
			toggle_playback(self->shell);
			return 1;
		}
		if (!ctrl && key == VGUI_KEY_LEFT)
		{
			seek_relative(self->shell, -5000.0);
			return 1;
		}
		if (!ctrl && key == VGUI_KEY_RIGHT)
		{
			seek_relative(self->shell, 5000.0);
			return 1;
		}
		if (ctrl && (key == VGUI_KEY_LEFT || key == VGUI_KEY_RIGHT))
		{
			vgui_event ev = {};
			ev.type = VGUI_EVENT_CLICK;
			if (key == VGUI_KEY_LEFT)
				on_prev_click(nullptr, &ev, &self->shell);
			else
				on_next_click(nullptr, &ev, &self->shell);
			return 1;
		}
		if (!ctrl && key == VGUI_KEY_UP)
		{
			nudge_volume(self->shell, 0.05f);
			return 1;
		}
		if (!ctrl && key == VGUI_KEY_DOWN)
		{
			nudge_volume(self->shell, -0.05f);
			return 1;
		}
		if (!ctrl && key == 'M')
		{
			toggle_mute(self->shell);
			return 1;
		}
		return 0;
	}

	// ---- 桌面歌词浮层 ----
	// 创建失败（透明窗口/交换链不支持）时只记录日志，主界面照常运行。
	bool create_desktop_lyrics()
	{
		if (!app || !fonts || !commands)
			return false;
		desktop_lyrics = std::make_unique<DesktopLyrics>();
		if (!desktop_lyrics->create(app, fonts, commands))
		{
			desktop_lyrics.reset();
			return false;
		}
		shell.desktop_lyrics = desktop_lyrics.get();
		desktop_lyrics->set_locked(shell.desktop_lyrics_locked);
		apply_desktop_lyrics_style(shell);
		const auto& ses = shell.store.session();
		desktop_lyrics->restore_position(ses.desktop_lyrics_x,
			ses.desktop_lyrics_y);
		desktop_lyrics->set_enabled(shell.desktop_lyrics_on);
		return true;
	}

	void destroy_desktop_lyrics()
	{
		if (!desktop_lyrics)
			return;
		desktop_lyrics->destroy();
		desktop_lyrics.reset();
		shell.desktop_lyrics = nullptr;
	}

	// ---- 迷你播放器（独立 os_window + vgui_context，主循环顺带渲染）----
	bool create_mini_player()
	{
		if (shell.mini_window)
			return true;
		if (!app || !fonts || !commands)
			return false;
		shell.mini_window = app->create("迷你播放器", 340, 180, ef_default, kMainWindowVsync);
		if (!shell.mini_window || !shell.mini_window->window)
		{
			shell.mini_window = nullptr;
			app_log("ERROR", std::string("mini player create failed: ") + SDL_GetError());
			return false;
		}
		SDL_SetWindowAlwaysOnTop(shell.mini_window->window, true);
		{
			const auto& ses = shell.store.session();
			if (ses.mini_x != -32000)
			{
				bool on_display = false;
				int display_count = 0;
				SDL_DisplayID* displays = SDL_GetDisplays(&display_count);
				if (displays)
				{
					for (int i = 0; i < display_count && !on_display; ++i)
					{
						SDL_Rect bounds{};
						if (SDL_GetDisplayBounds(displays[i], &bounds) &&
							ses.mini_x >= bounds.x && ses.mini_x < bounds.x + bounds.w &&
							ses.mini_y >= bounds.y && ses.mini_y < bounds.y + bounds.h)
							on_display = true;
					}
					SDL_free(displays);
				}
				if (on_display)
					SDL_SetWindowPosition(shell.mini_window->window, ses.mini_x, ses.mini_y);
			}
		}
		apply_app_icon(shell.mini_window);
		shell.mini_ui = vgui_create(fonts, 15.0f);
		shell.mini_canvas = shell.mini_ui ? commands->new_rvg(commands->ac) : nullptr;
		if (!shell.mini_ui || !shell.mini_canvas)
		{
			destroy_mini_player();
			return false;
		}
		music::i18n::install(shell.mini_ui);
		music::i18n::apply(shell.mini_ui,
			music::i18n::language_from_string(shell.store.language()));

		vgui_widget* root = vgui_root(shell.mini_ui);
		vgui_widget_set_layout(root, VGUI_LAYOUT_COLUMN);
		vgui_widget_set_align_items(root, VGUI_ALIGN_STRETCH);
		vgui_widget_set_background(root, kCard);
		vgui_widget_set_border(root, kTransparent, 0.0f);
		vgui_widget_set_padding(root, 12.0f, 10.0f, 12.0f, 10.0f);
		vgui_widget_set_gap(root, 8.0f);

		vgui_widget* top = vgui_widget_add(root, VGUI_PANEL, nullptr);
		vgui_widget_set_layout(top, VGUI_LAYOUT_ROW);
		vgui_widget_set_align_items(top, VGUI_ALIGN_CENTER);
		vgui_widget_set_gap(top, 10.0f);
		make_flat(top);
		vgui_widget* cover = vgui_widget_add(top, VGUI_PANEL, nullptr);
		vgui_widget_set_layout(cover, VGUI_LAYOUT_COLUMN);
		vgui_widget_set_align_items(cover, VGUI_ALIGN_CENTER);
		vgui_widget_set_justify(cover, VGUI_JUSTIFY_CENTER);
		vgui_widget_set_size(cover, 48.0f, 48.0f);
		vgui_widget_set_rounding(cover, 8.0f);
		vgui_widget_set_background(cover, kHoverBg);
		vgui_widget_set_input_enabled(cover, 0);
		vgui_widget* note = add_label(cover, "♪", 24.0f, kAccent);
		vgui_widget_set_input_enabled(note, 0);
		vgui_widget* texts = vgui_widget_add(top, VGUI_PANEL, nullptr);
		vgui_widget_set_layout(texts, VGUI_LAYOUT_COLUMN);
		vgui_widget_set_align_items(texts, VGUI_ALIGN_STRETCH);
		vgui_widget_set_grow(texts, 1.0f);
		vgui_widget_set_gap(texts, 2.0f);
		make_flat(texts);
		shell.mini_title = add_label(texts, "未在播放", 15.0f, kText);
		vgui_widget_set_max_size(shell.mini_title, 230.0f, 0.0f);
		shell.mini_artist = add_label(texts, "", 12.0f, kMuted);
		vgui_widget_set_max_size(shell.mini_artist, 230.0f, 0.0f);

		vgui_widget* prog = vgui_widget_add(root, VGUI_PANEL, nullptr);
		vgui_widget_set_layout(prog, VGUI_LAYOUT_ROW);
		vgui_widget_set_align_items(prog, VGUI_ALIGN_CENTER);
		vgui_widget_set_gap(prog, 8.0f);
		make_flat(prog);
		shell.mini_seek = vgui_widget_add(prog, VGUI_SLIDER, nullptr);
		vgui_widget_set_grow(shell.mini_seek, 1.0f);
		vgui_widget_set_range(shell.mini_seek, 0.0f, 1.0f);
		vgui_widget_set_step(shell.mini_seek, 0.0f);
		vgui_widget_set_value(shell.mini_seek, 0.0f);
		vgui_widget_set_accent(shell.mini_seek, kAccent);
		vgui_widget_on_event(shell.mini_seek, on_mini_seek_event, &shell);
		shell.mini_time = add_label(prog, "0:00 / 0:00", 12.0f, kMuted);
		vgui_widget_set_size(shell.mini_time, 76.0f, 20.0f);

		vgui_widget* btns = vgui_widget_add(root, VGUI_PANEL, nullptr);
		vgui_widget_set_layout(btns, VGUI_LAYOUT_ROW);
		vgui_widget_set_align_items(btns, VGUI_ALIGN_CENTER);
		vgui_widget_set_justify(btns, VGUI_JUSTIFY_CENTER);
		vgui_widget_set_gap(btns, 8.0f);
		make_flat(btns);
		add_outlined_button(btns, "上一首", on_mini_prev_click, &shell);
		{
			// 播放/暂停钮做成面板+标签：状态切换时标签文字才能更新。
			vgui_widget* play_box = vgui_widget_add(btns, VGUI_PANEL, nullptr);
			vgui_widget_set_layout(play_box, VGUI_LAYOUT_ROW);
			vgui_widget_set_align_items(play_box, VGUI_ALIGN_CENTER);
			vgui_widget_set_justify(play_box, VGUI_JUSTIFY_CENTER);
			vgui_widget_set_size(play_box, 52.0f, 34.0f);
			vgui_widget_set_rounding(play_box, 8.0f);
			vgui_widget_set_background(play_box, kHoverBg);
			vgui_widget_set_border(play_box, kBorder, 1.0f);
			shell.mini_play_label = add_label(play_box, "播放", 13.0f, kText);
			vgui_widget_set_input_enabled(shell.mini_play_label, 0);
			vgui_widget_set_cursor(play_box, VGUI_CURSOR_HAND);
			vgui_widget_on_event(play_box, on_mini_toggle_click, &shell);
		}
		add_outlined_button(btns, "下一首", on_mini_next_click, &shell);
		add_outlined_button(btns, "关闭", on_mini_close_click, &shell);

		shell.mini_window->viewport->ui = shell.mini_ui;
		int mw = 340, mh = 180;
		SDL_GetWindowSizeInPixels(shell.mini_window->window, &mw, &mh);
		if (mw <= 0 || mh <= 0)
		{
			mw = 340;
			mh = 180;
		}
		float scale = SDL_GetWindowDisplayScale(shell.mini_window->window);
		if (!std::isfinite(scale) || scale <= 0.0f)
			scale = 1.0f;
		vgui_context_set_ui_scale(shell.mini_ui, scale);
		vgui_context_set_size(shell.mini_ui, mw, mh);
		shell.mini_canvas->width = mw;
		shell.mini_canvas->height = mh;
		shell.mini_visible = true;
		shell.mini_last_ms = 0;
		shell.mini_shown_title.clear();
		shell.mini_shown_playing = false;
		app_log("INFO", "mini player created");
		return true;
	}

	void destroy_mini_player()
	{
		if (shell.mini_ui)
		{
			if (shell.mini_window && shell.mini_window->viewport)
				shell.mini_window->viewport->ui = nullptr;
			vgui_destroy(shell.mini_ui);
			shell.mini_ui = nullptr;
		}
		if (shell.mini_canvas)
		{
			if (commands)
				commands->destroy_rvg(shell.mini_canvas);
			shell.mini_canvas = nullptr;
		}
		// os_window 由 app_mgr 持有，随 app 一同回收，这里不 delete。
		shell.mini_window = nullptr;
		shell.mini_visible = false;
		shell.mini_title = shell.mini_artist = shell.mini_time = nullptr;
		shell.mini_seek = shell.mini_play_label = nullptr;
	}

	void render_mini_player_only()
	{
		if (!shell.mini_visible || !shell.mini_window || !shell.mini_window->window ||
			!shell.mini_ui || !shell.mini_canvas || !app)
			return;
		if (shell.mini_window->pending_close)
		{
			destroy_mini_player();
			return;
		}
		const Uint64 now = SDL_GetTicks();
		const music::audio::Snapshot snap = audio.snapshot();
		const bool playing = snap.state == music::audio::PlayerState::Playing;
		std::string title = snap.title;
		std::string artist;
		if (const auto* cur = shell.queue.current())
		{
			title = display_title(shell, cur->path);
			artist = display_detail(shell, cur->path);
		}
		if (title.empty())
			title = "未在播放";
		const bool changed = title != shell.mini_shown_title || playing != shell.mini_shown_playing;
		if (!changed && now - shell.mini_last_ms < 250)
			return;
		shell.mini_last_ms = now;
		if (changed)
		{
			shell.mini_shown_title = title;
			shell.mini_shown_playing = playing;
			if (shell.mini_title)
				vgui_widget_set_text(shell.mini_title, title.c_str());
			if (shell.mini_artist)
				vgui_widget_set_text(shell.mini_artist, artist.c_str());
			if (shell.mini_play_label)
				vgui_widget_set_text(shell.mini_play_label, TZ(playing ? "暂停" : "播放"));
		}
		if (shell.mini_seek && !shell.mini_seek_dragging && snap.duration_ms > 0.0)
			vgui_widget_set_value(shell.mini_seek,
				static_cast<float>(snap.position_ms / snap.duration_ms));
		if (shell.mini_time)
		{
			const std::string time_text =
				format_time(snap.position_ms) + " / " + format_time(snap.duration_ms);
			vgui_widget_set_text(shell.mini_time, time_text.c_str());
		}

		vgui_update(shell.mini_ui, 0.25f);
		vg_fbo_t* mfbo = &shell.mini_window->fbo;
		if (!vgpu_acquire_swapchain(app->vgctx, mfbo, 1, true))
			return;
		int mw = 340, mh = 180;
		SDL_GetWindowSizeInPixels(shell.mini_window->window, &mw, &mh);
		if (mw > 0 && mh > 0 &&
			(mw != shell.mini_canvas->width || mh != shell.mini_canvas->height))
		{
			vgui_context_set_size(shell.mini_ui, mw, mh);
			shell.mini_canvas->width = mw;
			shell.mini_canvas->height = mh;
		}
		commands->clear(shell.mini_canvas);
		commands->reset_clip(shell.mini_canvas, 1);
		vgui_draw(shell.mini_ui, commands, shell.mini_canvas);
		draw_datas_cx drawable;
		drawable.set(mfbo);
		drawable.add(shell.mini_canvas);
		drawable.render(app->vgctx);
		app->note_rendered(shell.mini_window);
	}

	// 按存储的组合键重新注册全局热键（创建时与录制保存后调用）。失败只记日志。
	void apply_global_hotkeys()
	{
#ifdef _WIN32
		if (!hotkey_hwnd)
			return;
		for (int id = 1; id <= 5; ++id)
			UnregisterHotKey(hotkey_hwnd, id);
		const auto& chords = shell.store.hotkeys();
		int registered = 0;
		for (int i = 0; i < 5; ++i)
		{
			if (RegisterHotKey(hotkey_hwnd, i + 1,
				static_cast<UINT>(chords[static_cast<std::size_t>(i)].mods) | MOD_NOREPEAT,
				static_cast<UINT>(chords[static_cast<std::size_t>(i)].vk)))
				++registered;
		}
		app_log(registered == 5 ? "INFO" : "ERROR",
			"global hotkeys registered " + std::to_string(registered) + "/5");
#endif
	}

	// 每帧刷新浮层内容并推进它自己的 vgui 上下文。主窗口最小化时也要
	// 调用，否则桌面歌词会停在最后一帧。
	void update_desktop_lyrics(float delta)
	{
		if (!desktop_lyrics || !shell.desktop_lyrics_on ||
			!desktop_lyrics->valid())
			return;
		const music::audio::Snapshot snap = audio.snapshot();
		const auto path = current_lyrics_path(shell, snap);
		refresh_lyrics_data(shell, path);
		const music::library::Track* track = path.empty()
			? nullptr : shell.library.find_by_path(path);
		// 曲库标签优先，其次解码器标题；浮层无时间轴时用标题占位。
		const std::string title = track && !track->title.empty()
			? track->title : snap.title;
		desktop_lyrics->update(delta, path, shell.lyrics_ready ? &shell.lyrics : nullptr,
			shell.lyrics_revision, title,
			// 校准偏移与歌词页同口径：浮层与页面看到同一条高亮。
			std::max(0.0, snap.position_ms + shell.lyrics_offset_ms),
			snap.duration_ms, kAccent);
		shell.desktop_lyrics_locked = desktop_lyrics->locked();
	}

	// 主窗口最小化或交换链获取失败时只渲染浮层，让歌词继续走。
	void render_desktop_lyrics_only()
	{
		if (desktop_lyrics && shell.desktop_lyrics_on && desktop_lyrics->valid())
		{
			draw_datas_cx drawable;
			desktop_lyrics->append_draw_data(drawable);
			drawable.render(app->vgctx);
		}
		render_mini_player_only();
	}

	void destroy()
	{
		running = false;
#ifdef _WIN32
		if (taskbar_list)
		{
			taskbar_list->Release();
			taskbar_list = nullptr;
		}
		for (HICON& icon : thumb_icons)
		{
			if (icon)
				DestroyIcon(icon);
			icon = nullptr;
		}
		if (thumb_pause_icon)
		{
			DestroyIcon(thumb_pause_icon);
			thumb_pause_icon = nullptr;
		}
		if (hotkey_hwnd)
		{
			for (int id = 1; id <= 5; ++id)
				UnregisterHotKey(hotkey_hwnd, id);
			hotkey_hwnd = nullptr;
		}
#endif
		app_log("INFO", "shutdown");
		app_log_shutdown();
		shell.waveform.cancel();
		// 退出前把播放现场落盘（冒烟测试与创建失败的会话都不写用户数据）。
		if (created && shell.persist_enabled && shell.audio)
		{
			const music::audio::Snapshot snap = audio.snapshot();
			capture_session(shell, snap);
			// 窗口状态记忆（M6）：位置/大小/最大化随会话一起写盘。最大化的
			// 窗口 GetWindowPosition 返回的是还原后几何，恢复时先摆位再最大化。
			if (window && window->window)
			{
				SDL_Window* sdl = window->window;
				int wx = 0, wy = 0, ww = 0, wh = 0;
				SDL_GetWindowPosition(sdl, &wx, &wy);
				SDL_GetWindowSize(sdl, &ww, &wh);
				music::playback::SessionState ses = shell.store.session();
				ses.win_x = wx;
				ses.win_y = wy;
				ses.win_w = ww;
				ses.win_h = wh;
				ses.win_maximized =
					(SDL_GetWindowFlags(sdl) & SDL_WINDOW_MAXIMIZED) != 0;
				shell.store.set_session(ses);
			}
			shell.store.save();
		}
		if (tray)
		{
			SDL_DestroyTray(tray);
			tray = nullptr;
		}
		audio.shutdown();
		if (!app)
			return;

		app->wait_gpu();
		// 浮层有自己的窗口/FBO/rvg/UI 上下文，必须在 GPU 空闲后、字体与
		// ovg 上下文释放前销毁。
		destroy_desktop_lyrics();
		destroy_mini_player();
		// 离屏烘焙的图标目标：GPU 空闲后、UI 上下文销毁前显式释放
		// （目标内部引用 owner context，必须在 vgui_destroy 之前销毁；
		// 不销毁则验证层报 VkImage 泄漏）。
		destroy_icon_targets();
		if (window)
			window->disable_accessibility();
		if (ui)
		{
			if (window && window->viewport)
				window->viewport->ui = nullptr;
			vgui_destroy(ui);
			ui = nullptr;
		}
		
		if (fonts)
		{
			delete_font_family(fonts);
			fonts = nullptr;
		}
		if (commands && canvas)
		{
			commands->destroy_rvg(canvas);
			canvas = nullptr;
		}
		if (commands)
		{
			free_ctx_cb(commands);
			commands = nullptr;
		}
		delete app;
		app = nullptr;
		window = nullptr;
	}

	void frame(float delta)
	{
		if (!app || !window || !ui)
		{
			running = false;
			return;
		}

		if (app->get_event() < 0 || window->pending_close)
		{
			running = false;
			return;
		}

		vg_fbo_t* fbo = &window->fbo;

		// 桌面歌词的呈现与主窗口渲染解耦：上一帧画进离屏纹理的歌词在这里
		// 回读并提交给分层窗口，随后才决定本帧要不要再录一份新的。
		if (desktop_lyrics)
			desktop_lyrics->present_pending();

		// 最小化到托盘：钩子拦下 SC_MINIMIZE 后只置标志，隐藏动作留到帧循环
		// 执行（钩子在消息处理同步触发，只适合最小工作）。单实例转交文件
		// 时也要把窗口从托盘带回来，否则播放了用户也看不到。
		if (pending_hide_to_tray)
		{
			pending_hide_to_tray = false;
			if (shell.minimize_to_tray && tray && window->window)
			{
				SDL_HideWindow(window->window);
				hidden_in_tray = true;
			}
		}
		if (pending_show_main)
		{
			pending_show_main = false;
			show_main_window();
		}

		// 最小化（或已隐藏到托盘）：交换链获取会阻塞/失败，跳过本帧绘制；但自动换歌、睡眠
		// 定时、SMTC 等播放逻辑必须继续跑，否则最小化听歌到曲末就停摆。
		if (hidden_in_tray ||
			(SDL_GetWindowFlags(window->window) & SDL_WINDOW_MINIMIZED) != 0)
		{
			refresh_player(shell);
			smtc_tick();
			tick_sleep_timer(shell, audio.snapshot());
			tick_ab_loop(shell, audio.snapshot());
			apply_hotkey_action(shell, std::exchange(pending_hotkey, 0));
			// 主窗口最小化不影响桌面歌词：浮层仍按播放进度更新并单独提交。
			update_desktop_lyrics(delta);
			render_desktop_lyrics_only();
			SDL_Delay(30);   // 最小化下 30ms 一拍，避免空转烧 CPU
			return;
		}

		// 按需渲染：先跑完这一帧的逻辑，再决定要不要获取交换链并重绘。
		// 尺寸用窗口真实像素同步，未绘制的帧也要保证布局与命中测试正确。
		int win_w = width;
		int win_h = height;
		SDL_GetWindowSizeInPixels(window->window, &win_w, &win_h);
		bool size_changed = false;
		if (win_w > 0 && win_h > 0 && (win_w != width || win_h != height))
		{
			width = win_w;
			height = win_h;
			vgui_context_set_size(ui, win_w, win_h);
			size_changed = true;
		}

		vgui_update(ui, delta);
		if (window)
			window->refresh_accessibility();
		// 搜索防抖：输入停顿 150ms 才应用一次，连续敲键不会每次重建列表。
		if (shell.search_pending_at != 0 &&
			SDL_GetTicks() - shell.search_pending_at >= 150)
			apply_search(shell);
		// 目录监听：变更静默期过后请求增量补扫（扫描中再触发会走补扫轮）。
		if (shell.library.consume_watch_request())
			shell.library.scan_async();
		// 后台扫描完成后，刷新当前页并提示；同时请求重建以免停留在空状态。
		if (shell.library.consume_dirty())
		{
			const auto& report = shell.library.last_scan_report();
			if (report.persistence == music::library::ScanReport::Persistence::Saved)
			{
				const auto& stats = report.stats;
				std::string msg = TZ("曲库已保存：") +
					std::to_string(shell.library.tracks().size()) + TZ(" 首");
				if (stats.added || stats.updated || stats.removed)
				{
					msg += TZ("（新增 ") + std::to_string(stats.added) +
						TZ(" / 更新 ") + std::to_string(stats.updated) +
						TZ(" / 移除 ") + std::to_string(stats.removed) + TZ("）");
				}
				else if (stats.unchanged)
					msg += "（全部未变化，已复用）";
				show_notice(shell, msg, 3500);
				app_log("INFO", "scan saved: " + msg);
			}
			else
			{
				show_notice(shell, "扫描完成，曲库未保存", 5500);
				app_log("ERROR", "scan finished but library.json was not saved");
			}
			// 扫描完成后自动跳到「扫描结果」页看概要与明细；全屏歌词页不打断，
			// 已在本页则原地刷新。
			if (shell.current_page != Page::Lyrics &&
				shell.current_page != Page::ScanResults)
				switch_page(shell, Page::ScanResults);
			shell.pending_ui_rebuild = true;
		}
		// 需要重建 UI 的操作（如切换主题）推迟到这里执行：此时已脱离事件
		// 回调栈，销毁旧控件是安全的。
		if (shell.pending_ui_rebuild)
		{
			shell.pending_ui_rebuild = false;
			shell.pending_content_rebuild = false; // rebuild_ui 已含内容区重建
			rebuild_ui(shell);
		}
		// 歌单/收藏等数据变化在事件回调里只置标记，到下一帧（已脱离回调栈）
		// 再重建内容区，避免菜单/对话框正在收尾时销毁控件。
		if (shell.pending_content_rebuild)
		{
			shell.pending_content_rebuild = false;
			if (shell.content)
				rebuild_content(shell);
		}
		if (shell.pending_search_refresh)
			refresh_search_results(shell);
		// 页面切换淡入推进（switch_page 置位）：起点到现在满 180ms 后定格为不透明。
		if (shell.page_fade_start != 0 && shell.content)
		{
			const float t = static_cast<float>(
				SDL_GetTicks() - shell.page_fade_start) / 180.0f;
			if (t >= 1.0f)
			{
				vgui_widget_set_opacity(shell.content, 1.0f);
				shell.page_fade_start = 0;
			}
			else
			{
				vgui_widget_set_opacity(shell.content, 1.0f - (1.0f - t) * (1.0f - t));
			}
		}
		layout_player_bar(shell, width);
		refresh_player(shell);
		smtc_tick();
		// 睡眠定时：到点前淡出、到点暂停；设置页可见时刷新剩余时间标签。
		if (shell.sleep_timer_on)
		{
			const music::audio::Snapshot snap = audio.snapshot();
			tick_sleep_timer(shell, snap);
			tick_ab_loop(shell, snap);
			apply_hotkey_action(shell, std::exchange(pending_hotkey, 0));
#ifdef _WIN32
			if (taskbar_list && hotkey_hwnd)
			{
				const bool playing = snap.state == music::audio::PlayerState::Playing;
				if (playing != thumb_playing_shown)
				{
					thumb_playing_shown = playing;
					THUMBBUTTON button = {};
					button.dwMask = THB_ICON;
					button.iId = 2;
					button.hIcon = playing ? thumb_pause_icon : thumb_icons[1];
					taskbar_list->ThumbBarUpdateButtons(hotkey_hwnd, 1, &button);
				}
			}
#endif
		}
		if (shell.sleep_time_label)
			set_text(shell.sleep_time_label, shell.shown_sleep_text,
				sleep_remaining_text(shell));

		update_desktop_lyrics(delta);

		// 冒烟测试逐帧强制重绘，保持“渲染 N 帧”的既有语义。
		if (smoke_render_all)
			window->request_render(0);

		const music::audio::Snapshot snap = audio.snapshot();
		const bool playing = snap.state == music::audio::PlayerState::Playing ||
			snap.state == music::audio::PlayerState::Loading;
		// 歌词页频谱：播放中持续变化；暂停后还需要几帧把柱子和峰值衰减到 0。
		bool spectrum_moving = false;
		if (shell.current_page == Page::Lyrics && shell.spectrum_widget)
		{
			for (const float v : shell.spectrum_display)
				if (v > 0.002f) { spectrum_moving = true; break; }
			if (!spectrum_moving)
			{
				for (const float v : shell.spectrum_peaks)
					if (v > 0.002f) { spectrum_moving = true; break; }
			}
		}
		// 流光配色随时间流动，是歌词页的常驻动画；但只在播放中（或频谱
		// 还在衰减）时保留，暂停静止后停帧，避免停在歌词页时空耗 GPU。
		const bool flow_animation = shell.current_page == Page::Lyrics &&
			shell.spectrum_widget && shell.spectrum_flow &&
			(playing || spectrum_moving);
		const Uint64 now = SDL_GetTicks();
		const bool continuous = playing || spectrum_moving || flow_animation;
		const bool lyrics_page = shell.current_page == Page::Lyrics &&
			shell.spectrum_widget;
		// 逐字歌词（增强 LRC/KRC）和流光配色需要 60fps；频谱、普通 LRC
		// 和纯音乐按 30fps。
		bool lyrics_smooth = lyrics_page && shell.spectrum_flow;
		if (lyrics_page && !lyrics_smooth && !shell.lyrics_leading &&
			shell.lyrics_active < shell.lyrics.lines.size())
			lyrics_smooth = !shell.lyrics.lines[shell.lyrics_active].spans.empty();
		const Uint64 playback_interval = lyrics_page && lyrics_smooth
			? kMainLyricsPageIntervalMs : kMainPlaybackIntervalMs;
		// deadline 以「上一帧开始时刻」为基准：渲染本身的耗时不会挤进
		// 下一帧间隔，也不会因为 8ms 轮询取整把 16ms 帧拖成 24/32ms。
		const Uint64 next_playback_ms = last_main_render_ms + playback_interval;
		const Uint64 frame_now = SDL_GetTicks();
		const bool playback_frame = continuous && frame_now >= next_playback_ms;

		bool render_due = app->should_render(window) || size_changed;
		if (render_due && !size_changed && !playback_frame)
		{
			// should_render 为真但没有任何脏标记：只剩动画在请求帧。
			// 搜索框保持焦点时，vgui 的编辑光标会一直请求 60fps；这种
			// 情况下降到 4fps（窗口不在前台则停帧），其它动画（菜单、
			// 弹窗、提示、拖拽）仍按原节奏立即重绘。
			const bool dirty = window->needs_render ||
				window->settle_frames > 0 ||
				vgui_context_paint_revision(ui) != window->last_paint_revision;
			if (!dirty)
			{
				vgui_widget* focus = vgui_get_focus(ui);
				const bool idle_caret = focus &&
					vgui_widget_get_kind(focus) == VGUI_EDIT &&
					!vgui_modal_active(ui) &&
					!vgui_context_get_open_menu(ui) &&
					!vgui_context_tooltip_visible(ui) &&
					!vgui_context_has_pointer_capture(ui) &&
					vgui_toast_count(ui) == 0;
				if (idle_caret)
				{
					const bool foreground =
						(SDL_GetWindowFlags(window->window) &
							SDL_WINDOW_INPUT_FOCUS) != 0;
					render_due = foreground &&
						now - last_main_render_ms >= kIdleCaretIntervalMs;
				}
			}
		}

		if (!render_due && !playback_frame)
		{
			// 主窗口没有可见变化：只把桌面歌词这一帧补上，然后睡到动画
			// deadline；连续播放时最多睡 8ms，兼顾输入响应和 60fps 精度。
			render_desktop_lyrics_only();
			Uint32 wait_ms = 16;
			if (continuous)
			{
				const Uint64 remaining = next_playback_ms > frame_now
					? next_playback_ms - frame_now : 1;
				wait_ms = static_cast<Uint32>(std::min<Uint64>(remaining, 8));
			}
			SDL_Delay(std::max<Uint32>(wait_ms, 1));
			return;
		}

		const Uint64 render_start_ms = SDL_GetTicks();
		if (!vgpu_acquire_swapchain(app->vgctx, fbo, 1, true))
		{
			// 主窗口交换链暂时不可用（遮挡/最小化边缘）时，浮层仍可渲染。
			// 失败通常是瞬态，睡一拍避免空转把 CPU 打满。
			render_desktop_lyrics_only();
			SDL_Delay(8);
			return;
		}

		const int w = static_cast<int>(fbo->display_size.x);
		const int h = static_cast<int>(fbo->display_size.y);
		if (w <= 0 || h <= 0)
		{
			render_desktop_lyrics_only();
			SDL_Delay(8);
			return;
		}

		if (w != width || h != height)
		{
			width = w;
			height = h;
			vgui_context_set_size(ui, w, h);
		}
		if (fbo->upsize)
		{
			fbo->upsize = false;
			canvas->width = w;
			canvas->height = h;
		}

		commands->clear(canvas);
		commands->reset_clip(canvas, 1);
		vgui_draw(ui, commands, canvas);

		draw_datas_cx drawable;
		drawable.set(fbo);
		drawable.add(canvas);
		// 浮层与主窗口共用一个命令缓冲：append 会把浮层 fbo 记录到条目里，
		// vgpu_render_frame 为每个 FBO 各编码一个 render pass。
		if (desktop_lyrics)
			desktop_lyrics->append_draw_data(drawable);
		drawable.render(app->vgctx);

		// 本帧主窗口已提交：清脏标记并记录帧开始时刻。下一帧 deadline
		// 从这里加间隔，渲染耗时不会顺延 60/30fps 的节拍。
		app->note_rendered(window);
		last_main_render_ms = render_start_ms;
		render_mini_player_only();
	}
};

namespace {

void on_mini_click(vgui_widget* widget, const vgui_event* event, void* user)
{
	(void)widget;
	if (!event || event->type != VGUI_EVENT_CLICK || !user)
		return;
	auto* shell = static_cast<Shell*>(user);
	if (!shell->mini_window)
	{
		if (shell->mini_create_fn)
			shell->mini_create_fn(shell);
		return;
	}
	shell->mini_visible = !shell->mini_visible;
	if (shell->mini_window->window)
	{
		if (shell->mini_visible)
		{
			SDL_ShowWindow(shell->mini_window->window);
			SDL_RaiseWindow(shell->mini_window->window);
		}
		else
		{
			SDL_HideWindow(shell->mini_window->window);
		}
	}
	shell->mini_last_ms = 0;
}

void on_mini_prev_click(vgui_widget* widget, const vgui_event* event, void* user)
{
	(void)widget;
	if (!event || event->type != VGUI_EVENT_CLICK || !user)
		return;
	auto* shell = static_cast<Shell*>(user);
	vgui_event ev = {};
	ev.type = VGUI_EVENT_CLICK;
	on_prev_click(nullptr, &ev, shell);
}

void on_mini_next_click(vgui_widget* widget, const vgui_event* event, void* user)
{
	(void)widget;
	if (!event || event->type != VGUI_EVENT_CLICK || !user)
		return;
	auto* shell = static_cast<Shell*>(user);
	vgui_event ev = {};
	ev.type = VGUI_EVENT_CLICK;
	on_next_click(nullptr, &ev, shell);
}

void on_mini_toggle_click(vgui_widget* widget, const vgui_event* event, void* user)
{
	(void)widget;
	if (!event || event->type != VGUI_EVENT_CLICK || !user)
		return;
	toggle_playback(*static_cast<Shell*>(user));
}

void on_mini_close_click(vgui_widget* widget, const vgui_event* event, void* user)
{
	(void)widget;
	if (!event || event->type != VGUI_EVENT_CLICK || !user)
		return;
	auto* shell = static_cast<Shell*>(user);
	shell->mini_visible = false;
	if (shell->mini_window && shell->mini_window->window)
		SDL_HideWindow(shell->mini_window->window);
}

void on_mini_seek_event(vgui_widget* widget, const vgui_event* event, void* user)
{
	if (!event || !user)
		return;
	auto* shell = static_cast<Shell*>(user);
	if (!shell->audio)
		return;
	if (event->type == VGUI_EVENT_MOUSE_DOWN)
	{
		shell->mini_seek_dragging = true;
		return;
	}
	if (event->type == VGUI_EVENT_MOUSE_UP)
	{
		shell->mini_seek_dragging = false;
		const auto snap = shell->audio->snapshot();
		if (snap.duration_ms > 0.0)
			shell->audio->seek(vgui_widget_get_value(widget) * snap.duration_ms, snap.playback_id);
	}
}

} // namespace

VguiHost::VguiHost() : impl_(std::make_unique<Impl>()) {}

VguiHost::~VguiHost() = default;

bool VguiHost::create(const char* title, int width, int height)
{
	if (!impl_ || impl_->app)
		return false;

	Impl& self = *impl_;

	self.app = new app_mgr();
	self.app->set_msaa_samples(8);

	self.fonts = new_font_family(self.app->font_ctx,
		"Microsoft YaHei UI,Microsoft YaHei,Segoe UI Emoji,Segoe UI,Tahoma,Arial,Segoe UI Symbol", nullptr);

	self.commands = new_ctx_cb();
	if (self.commands)
		self.canvas = self.commands->new_rvg(self.commands->ac);

	if (!self.fonts || !self.commands || !self.canvas)
	{
		std::fprintf(stderr, "vgui host: failed to create font/render context\n");
		self.destroy();
		return false;
	}

	// playback.json 里的显卡偏好必须在创建 GPU 设备之前读取；显式环境变量
	// 仍作为调试覆盖，未设置时按设置项选择低功耗/高性能适配器。
	const std::uint64_t store_t0 = SDL_GetTicks();
	if (self.shell.store.load())
	{
		std::printf("[playback] restored %zu playlists, %zu history entries, "
			"%zu queued tracks\n",
			self.shell.store.playlists().size(),
			self.shell.store.history(0).size(),
			self.shell.store.session().queue.size());
	}
	const std::uint64_t store_t1 = SDL_GetTicks();
	if (!SDL_GetHint(SDL_HINT_RENDER_GPU_LOW_POWER))
		SDL_SetHint(SDL_HINT_RENDER_GPU_LOW_POWER,
			self.shell.store.gpu_prefer_low_power() ? "1" : "0");

	if (!self.app->init_gpu(true) && !self.app->init_gpu(false))
	{
		std::fprintf(stderr, "vgui host: failed to create GPU device: %s\n", SDL_GetError());
		self.destroy();
		return false;
	}

	// ---- 数据加载先于窗口创建 ----
	// 旧顺序是「先建窗、再加载」：大曲库加载的几百毫秒里窗口一片空白，
	// 数据就绪后主题界面才突然出现，观感很差。现在先把曲库与播放数据
	// 读进内存、恢复配色主题，再创建窗口——窗口出现时即是最终主题与
	// 完整数据，首屏一帧到位。
	const std::uint64_t t0 = SDL_GetTicks();
	if (self.shell.library.load())
	{
		std::printf("[library] restored %zu tracks from %s\n",
			self.shell.library.tracks().size(),
			music::library::path_to_utf8(
				self.shell.library.storage_path()).c_str());
	}
	const std::uint64_t t1 = SDL_GetTicks();
	// 滚动日志落到曲库文件同级的 logs/ 目录；初始化失败不阻塞启动。
	app_log_init(self.shell.library.storage_path().parent_path() / "logs");
	self.shell.library.start_watching();
	// 恢复持久化的配色主题：调色板与 shell.dark/theme_index 在建窗与
	// 首屏构建之前就位。注意 apply_palette 收的是主题下标，不能把
	// shell.dark（bool）隐式传进去——true 会变成下标 1（亮色）。
	{
		load_custom_theme(self.shell.library.storage_path().parent_path());
		self.shell.theme_index = std::clamp(self.shell.store.theme_index(),
			0, theme_count() - 1);
		self.shell.dark = kThemes[self.shell.theme_index].dark;
		apply_palette(self.shell.theme_index);
		self.shell.reduce_animations = self.shell.store.reduce_animations();
		self.shell.song_sort_mode = std::clamp(self.shell.store.song_sort_mode(), 0, 6);
		self.shell.rg_enabled = self.shell.store.rg_enabled();
	self.shell.minimize_to_tray = self.shell.store.minimize_to_tray();
	// 恢复上次所在页：必须是 build_layout 之前定死；歌词页（序号为枚举末位）
	// 不恢复（存的本来就是返回页），越界值回落首页（Shell 默认值）。
	if (const int saved_page = self.shell.store.session().page;
		saved_page >= 0 && saved_page < static_cast<int>(Page::Lyrics))
		self.shell.current_page = static_cast<Page>(saved_page);
	self.shell.lyrics_offset_ms = std::clamp(
		self.shell.store.session().lyrics_offset_ms, -2000, 2000);
		self.shell.spectrum_centered = self.shell.store.spectrum_centered();
		self.shell.spectrum_flow = self.shell.store.spectrum_flow();
		self.shell.gpu_prefer_low_power =
			self.shell.store.gpu_prefer_low_power();
		// 桌面歌词开关/锁定态：在首屏构建前恢复，设置页开关与播放栏
		// 「词」按钮才能显示正确状态。
		self.shell.desktop_lyrics_on =
			self.shell.store.session().desktop_lyrics;
		self.shell.desktop_lyrics_locked =
			self.shell.store.session().desktop_lyrics_locked;
		self.shell.desktop_lyrics_follow_theme =
			self.shell.store.session().desktop_lyrics_follow_theme;
		self.shell.desktop_lyrics_color =
			self.shell.store.session().desktop_lyrics_color;
		self.shell.desktop_lyrics_stroke_color =
			self.shell.store.session().desktop_lyrics_stroke_color;
		self.shell.desktop_lyrics_stroke_width =
			self.shell.store.session().desktop_lyrics_stroke_width;
		self.shell.desktop_lyrics_shadow_color =
			self.shell.store.session().desktop_lyrics_shadow_color;
		self.shell.desktop_lyrics_shadow_x =
			self.shell.store.session().desktop_lyrics_shadow_x;
		self.shell.desktop_lyrics_shadow_y =
			self.shell.store.session().desktop_lyrics_shadow_y;
		self.shell.desktop_lyrics_base_color =
			self.shell.store.session().desktop_lyrics_base_color;
	}

	// 窗口直接以保存的尺寸创建（M6 窗口状态记忆），避免「默认尺寸→
	// 建窗后再缩放」的闪动；位置仍需建窗后设置。
	int win_w = width, win_h = height;
	bool win_maximized = false;
	{
		const auto& ses = self.shell.store.session();
		if (ses.win_w >= 400 && ses.win_h >= 240)
		{
			win_w = ses.win_w;
			win_h = ses.win_h;
			win_maximized = ses.win_maximized;
		}
	}
	self.shell.gpu_frame_trial_status = configure_gpu_frame_trial(
		self.app->device, kMainWindowVsync, self.shell.store.gpu_single_frame_trial());
	self.window = self.app->create(title, win_w, win_h, ef_default, kMainWindowVsync);
	if (!self.window)
	{
		std::fprintf(stderr, "vgui host: failed to create window\n");
		self.destroy();
		return false;
	}

	apply_app_icon(self.window);
	self.shell.main_window = self.window;
	// 主窗口按需渲染：只有内容变化或动画进行时才获取交换链并提交。
	self.app->set_render_on_change(true);

	self.width = win_w;
	self.height = win_h;
	self.ui = vgui_create(self.fonts, 15.0f);
	if (!self.ui)
	{
		std::fprintf(stderr, "vgui host: failed to create vgui context\n");
		self.destroy();
		return false;
	}

	self.shell.ui = self.ui;
	// i18n：注册英文词条表（幂等），再按持久化偏好激活语言。
	// 必须在 build_layout 之前，之后创建的控件才能取到正确译文。
	music::i18n::install(self.ui);
	music::i18n::apply(self.ui,
		music::i18n::language_from_string(self.shell.store.language()));
	apply_theme(self.ui);
	apply_animation_speed(self.shell);
	vgui_context_set_size(self.ui, win_w, win_h);
	self.shell.audio = &self.audio;
	self.shell.mini_host = &self;
	self.shell.mini_create_fn = [](Shell* s) {
		return static_cast<Impl*>(s->mini_host)->create_mini_player();
	};
	create_icons(self.shell, self.ui, self.commands, self.app->vgctx);
#ifdef _WIN32
	// 单实例转交（M6）：二次启动经 WM_COPYDATA 送来文件路径（换行分隔）。
	// 钩子在窗口线程同步触发，直接入队并从第一个开始播放。
	SDL_SetWindowsMessageHook([](void* ud, MSG* msg) -> bool
	{
		auto* self = static_cast<Impl*>(ud);
		if (!self)
			return true;
		if (msg->message == WM_HOTKEY)
		{
			self->pending_hotkey = static_cast<int>(msg->wParam);
			return true;
		}
		if (msg->message == WM_COMMAND && HIWORD(msg->wParam) == THBN_CLICKED)
		{
			// 缩略图按钮 id: 1 上一首 / 2 播放暂停 / 3 下一首 -> 复用热键动作码 3/1/2。
			switch (LOWORD(msg->wParam))
			{
			case 1: self->pending_hotkey = 3; break;
			case 2: self->pending_hotkey = 1; break;
			case 3: self->pending_hotkey = 2; break;
			default: break;
			}
			return true;
		}
		if (msg->message == WM_SYSCOMMAND && (msg->wParam & 0xFFF0) == SC_MINIMIZE &&
			msg->hwnd == self->hotkey_hwnd)
		{
			// 最小化到托盘（只管主窗口，迷你窗的最小化照常）：丢弃系统最小化命令
			// （返回 false），改由帧循环隐藏窗口；托盘没建出来时放行走正常最小化。
			if (self->shell.minimize_to_tray && self->tray)
			{
				self->pending_hide_to_tray = true;
				return false;
			}
			return true;
		}
		if (msg->message != WM_COPYDATA)
			return true;
		const auto* cds = reinterpret_cast<const COPYDATASTRUCT*>(msg->lParam);
		if (!cds || cds->dwData != 0x4D555331 /* 'MUS1' */ || !cds->lpData)
			return true;
		const std::string paths(static_cast<const char*>(cds->lpData),
			cds->cbData);
		auto& shell = self->shell;
		const char path_sep = static_cast<char>(0x0A);
		std::size_t first = music::playback::PlayQueue::npos;
		std::size_t added = 0;
		std::size_t begin = 0;
		for (;;)
		{
			const std::size_t end = paths.find(path_sep, begin);
			const std::string line = paths.substr(begin,
				end == std::string::npos ? std::string::npos : end - begin);
			if (!line.empty())
			{
				shell.queue.add(line);
				if (first == music::playback::PlayQueue::npos)
					first = shell.queue.size() - 1;
				++added;
			}
			if (end == std::string::npos)
				break;
			begin = end + 1;
		}
		if (added > 0)
		{
			play_queue_index(shell, first);
			// 窗口可能藏在托盘里：转交文件要顺带把主窗口带回来。
			self->pending_show_main = true;
			show_notice(shell, TZ("已加入 ") + std::to_string(added) +
				" 首并开始播放", 2500);
		}
		return true;
	}, &self);  // 回调按 Impl* 解引用，必须传 &self（传 this 会错位）

	// 全局快捷键（P2）：Ctrl+Alt+Space/←/→/↑/↓，窗口失焦也能控制播放。
	// 注册失败（被其它程序占用）只记日志，不影响普通快捷键。
	if (self.window && self.window->window)
	{
		SDL_PropertiesID props = SDL_GetWindowProperties(self.window->window);
		self.hotkey_hwnd = static_cast<HWND>(SDL_GetPointerProperty(
			props, SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));
	}
	if (self.hotkey_hwnd)
	{
		self.apply_global_hotkeys();

		// 任务栏缩略图按钮（上一首/播放暂停/下一首）：COM 初始化探测与 SMTC 同模式，
		// 本处拿到引用后不配对 CoUninitialize（进程级，退出由系统回收）。
		CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
		ITaskbarList3* taskbar = nullptr;
		if (SUCCEEDED(CoCreateInstance(CLSID_TaskbarList, nullptr, CLSCTX_INPROC_SERVER,
			IID_PPV_ARGS(&taskbar))) && taskbar)
		{
			if (SUCCEEDED(taskbar->HrInit()))
			{
				self.taskbar_list = taskbar;
				self.thumb_icons[0] = make_transport_icon(0);
				self.thumb_icons[1] = make_transport_icon(1);
				self.thumb_pause_icon = make_transport_icon(2);
				self.thumb_icons[2] = make_transport_icon(3);
				THUMBBUTTON buttons[3] = {};
				auto setup_button = [](THUMBBUTTON& b, UINT id, HICON icon, const wchar_t* tip) {
					b.dwMask = THB_ICON | THB_TOOLTIP | THB_FLAGS;
					b.iId = id;
					b.hIcon = icon;
					b.dwFlags = THBF_ENABLED;
					lstrcpynW(b.szTip, tip, static_cast<int>(std::size(b.szTip)));
				};
				setup_button(buttons[0], 1, self.thumb_icons[0], L"上一首");
				setup_button(buttons[1], 2, self.thumb_icons[1], L"播放/暂停");
				setup_button(buttons[2], 3, self.thumb_icons[2], L"下一首");
				const HRESULT hr = taskbar->ThumbBarAddButtons(self.hotkey_hwnd, 3, buttons);
				app_log(SUCCEEDED(hr) ? "INFO" : "ERROR",
					"taskbar thumb buttons hr=" + std::to_string(static_cast<long>(hr)));
			}
			else
			{
				taskbar->Release();
			}
		}
	}
#endif

	if (SDL_getenv("MUSIC_MINI_TEST"))
	{
		// 走和播放栏「迷你」按钮相同的转发回调，覆盖 mini_host 指针对齐。
		const bool ok = self.shell.mini_create_fn && self.shell.mini_create_fn(&self.shell);
		app_log(ok ? "INFO" : "ERROR", "mini player test create");
	}

	// 整窗接受资源管理器拖入的音频/文件夹（M6）。vgui 会拷贝 target 结构，
	// 队列/歌单列表的行拖拽目标更深、只拦截内部拖拽，文件拖放会转发到
	// handle_os_file_drop。
	{
		vgui_drop_target file_drop_target = {};
		file_drop_target.can_accept = osfile_can_accept;
		file_drop_target.hover = osfile_hover;
		file_drop_target.drop = osfile_drop;
		file_drop_target.user = &self.shell;
		vgui_widget_set_drop_target(vgui_root(self.ui), &file_drop_target);
	}

	// ---- 托盘（M6，SDL_tray）：播放控制 + 退出 ----
	{
		const std::vector<std::uint8_t> rgba = render_app_icon(64);
		SDL_Surface* icon = SDL_CreateSurfaceFrom(64, 64,
			SDL_PIXELFORMAT_RGBA32,
			const_cast<std::uint8_t*>(rgba.data()), 64 * 4);
		self.tray = SDL_CreateTray(icon, "音乐 — 本地音乐播放器");
		SDL_DestroySurface(icon);
		if (self.tray)
		{
			SDL_TrayMenu* menu = SDL_CreateTrayMenu(self.tray);
			auto add_cmd = [&](const char* label, int cmd)
			{
				self.tray_targets.emplace_back(
					std::make_unique<Impl::TrayCmd>(&self, cmd));
				SDL_TrayEntry* entry = SDL_InsertTrayEntryAt(menu, -1, label,
					SDL_TRAYENTRY_BUTTON);
				if (entry)
				{
					SDL_SetTrayEntryCallback(entry,
						[](void* ud, SDL_TrayEntry*)
						{
							auto* tc = static_cast<Impl::TrayCmd*>(ud);
							if (tc && tc->self)
								tc->self->handle_tray_command(tc->cmd);
						}, self.tray_targets.back().get());
				}
			};
			add_cmd(TZ("显示主窗口"), 3);
			add_cmd(TZ("播放 / 暂停"), 0);
			add_cmd(TZ("上一首"), 1);
			add_cmd(TZ("下一首"), 2);
			SDL_InsertTrayEntryAt(menu, -1, nullptr, 0);   // label=null 即分隔线
			add_cmd(TZ("退出"), 4);
		}
	}
	// 恢复窗口位置：目标点不在任何显示器上（拔掉显示器等）时保留默认
	// 位置，避免窗口丢到屏幕外；尺寸已在建窗时采用，最后再最大化。
	{
		const auto& ses = self.shell.store.session();
		if (self.window->window)
		{
			SDL_Window* sdl = self.window->window;
			if (ses.win_x != -32000 && ses.win_y != -32000 &&
				window_point_on_display(ses.win_x, ses.win_y))
				SDL_SetWindowPosition(sdl, ses.win_x, ses.win_y);
			if (win_maximized)
				SDL_MaximizeWindow(sdl);
		}
	}
	const std::uint64_t t2 = SDL_GetTicks();
	// 桌面歌词浮层：透明置顶窗口 + 独立 vgui/rvg。创建失败不影响主界面，
	// 只是「词」按钮/快捷键暂时没有可显示的窗口。
	if (self.create_desktop_lyrics())
		std::printf("[desktop-lyrics] ready (%s)\n",
			self.shell.desktop_lyrics_on ? "enabled" : "hidden");
	else
		std::fprintf(stderr, "[desktop-lyrics] unavailable\n");
	build_layout(self.ui, self.shell);
	const std::uint64_t t3 = SDL_GetTicks();
	// 启动分段耗时：大曲库下用来看瓶颈在磁盘/JSON 还是首屏构建。
	std::printf("[startup] library=%llums playback=%llums ui=%llums\n",
		static_cast<unsigned long long>(t1 - t0),
		static_cast<unsigned long long>(store_t1 - store_t0),
		static_cast<unsigned long long>(t3 - t2));
	vgui_context_add_key_handler(self.ui, &Impl::on_key, &self);

	if (self.audio.initialize())
	{
		self.audio.set_volume(0.8f);
		// 输出设备：按保存的设备名解析（音频已初始化，枚举可用）；找不到保持系统默认。
		if (const std::string& want = self.shell.store.output_device_name(); !want.empty())
		{
			for (const auto& dev : music::audio::enumerate_playback_devices())
			{
				if (dev.name == want)
				{
					self.audio.set_output_device(dev.id);
					break;
				}
			}
		}
		// 设备热插拔（M6）：输出设备被移除时重建输出并恢复播放。事件监听
		// 只做比对与置请求，实际重建由引擎 worker 线程安全执行。
		SDL_AddEventWatch([](void* ud, SDL_Event* event) -> bool
		{
			auto* self = static_cast<Impl*>(ud);
			if (!self)
				return true;
			// 迷你播放器窗口的关闭按钮只隐藏不销毁（窗口由 app_mgr 持有）。
			if (event->type == SDL_EVENT_WINDOW_CLOSE_REQUESTED &&
				self->shell.mini_window && self->shell.mini_window->window &&
				event->window.windowID == SDL_GetWindowID(self->shell.mini_window->window))
			{
				SDL_HideWindow(self->shell.mini_window->window);
				self->shell.mini_visible = false;
				return false;
			}
			if (event->type != SDL_EVENT_AUDIO_DEVICE_REMOVED)
				return true;
			if (self->audio.output_device() != 0 &&
				event->adevice.which == self->audio.output_device())
				self->audio.recover_device();
			return true;
		}, &self);
	}
	else
	{
		app_log("ERROR", "audio device init failed: " + self.audio.last_error());
		show_notice(self.shell, TZ("音频设备初始化失败：") + self.audio.last_error(), 6000);
	}

	restore_session(self.shell);
	// 均衡器设置随 playback.json 恢复，直接交给引擎（无需等待播放）。
	self.shell.eq = self.shell.store.eq();
	self.audio.set_equalizer(self.shell.eq);
	// 交叉淡化设置同理。
	self.shell.crossfade = self.shell.store.crossfade();
	self.audio.set_crossfade(self.shell.crossfade.enabled,
		self.shell.crossfade.seconds);
	// MIDI 调音随 playback.json 恢复，交给引擎供其后播放的 MIDI 使用。
	self.shell.midi_tuning = self.shell.store.midi_tuning();
	self.audio.set_midi_config(self.shell.store.midi_config());
	self.shell.playback_speed_pct =
		std::clamp(self.shell.store.playback_speed_pct(), 50, 200);
	self.audio.set_speed(static_cast<double>(self.shell.playback_speed_pct) / 100.0);
	self.window->viewport->ui = self.ui;
	// 无障碍：给主窗口挂 Windows UIA 提供者（无 HWND/非 Windows 平台自动跳过）。
	self.window->enable_accessibility();
	app_log("INFO", "startup, tracks=" + std::to_string(self.shell.library.tracks().size()));
	self.running = true;
	self.created = true;
	return true;
}

void VguiHost::play_file(const std::string& path)
{
	if (!impl_ || path.empty())
		return;
	// 走队列而不是直接喂给解码器：否则「正在播放」但队列页是空的，
	// 上一首/下一首也没有可切的目标。先攒到 pending_paths，等帧循环里
	// 再入队——冒烟测试会在 run() 里关闭持久化，避免污染用户数据文件。
	if (impl_->shell.audio)
		impl_->shell.pending_paths.push_back(path);
	else
		impl_->audio.play_file(path);
}

int VguiHost::run(int max_frames)
{
	if (!impl_ || !impl_->running)
		return 1;

	// 冒烟测试只验证窗口/渲染链路，不读写用户播放数据。
	if (max_frames > 0)
	{
		impl_->shell.persist_enabled = false;
		// 按需渲染下静止页面不会重绘；冒烟测试保持逐帧提交的既有语义。
		impl_->smoke_render_all = true;
		if (!test_player_bar_layout(impl_->fonts))
			return 1;
		// MUSIC_EQ_DIALOG_TEST=1：构建并打开均衡器对话框，覆盖竖排滑杆、
		// 数值框与 modal 生命周期。对话框会在帧循环里被正常渲染。
		const char* eq_test = SDL_getenv("MUSIC_EQ_DIALOG_TEST");
		if (eq_test && *eq_test == '1')
		{
			// 数值框过滤回归：非法字符剔除、越界夹取、输入中前缀保留。
			std::string clean;
			double value = 0.0;
			bool complete = false;
			sanitize_eq_number("1a.25", clean, value, complete);
			const bool filter_ok = clean == "1.25" && complete &&
				std::abs(value - 1.25) < 1e-9;
			sanitize_eq_number("99", clean, value, complete);
			const bool clamp_ok = clean == "12.0" && complete && value == 12.0;
			sanitize_eq_number("-", clean, value, complete);
			const bool prefix_ok = clean == "-" && !complete;
			std::printf("[eq-dialog-test] filter=%s clamp=%s prefix=%s\n",
				filter_ok ? "ok" : "FAIL", clamp_ok ? "ok" : "FAIL",
				prefix_ok ? "ok" : "FAIL");
			if (!filter_ok || !clamp_ok || !prefix_ok)
				return 1;
			open_eq_dialog(impl_->shell);
		}
		// MUSIC_I18N_TEST=1：验证词条表加载、中英切换、模板翻译与持久化。
		const char* i18n_test = SDL_getenv("MUSIC_I18N_TEST");
		if (i18n_test && *i18n_test == '1')
		{
			using namespace music::i18n;
			const bool loaded = entry_count() >= 450;
			// 中文模式：key 原样返回；英文模式：查表返回译文。
			apply(impl_->shell.ui, Language::Chinese);
			const bool zh_ok = std::string(tg("歌曲")) == "歌曲";
			apply(impl_->shell.ui, Language::English);
			const bool en_ok = std::string(tg("歌曲")) == "Songs" &&
				std::string(tg("均衡器")) == "Equalizer";
			// 语言名保留原生写法：英文模式下“中文”按钮不能变成 Chinese。
			const bool lang_name_ok = std::string(tg("中文")) == "中文";
			// 动态模板：中英语序不同，格式化后都要带数量。
			const std::string fmt = tgf("%u 秒后暂停", 5);
			const bool fmt_ok = fmt.find('5') != std::string::npos;
			// 未命中 key 回退原文（图标/数据不破版）。
			const bool fallback_ok = std::string(tg("词")) == "词";
			// 持久化往返。
			impl_->shell.store.set_language("en");
			const bool persist_ok = impl_->shell.store.language() == "en";
			impl_->shell.store.set_language("zh");
			// 切回中文并请求整树重建，覆盖 rebuild 后动态文案重刷。
			apply(impl_->shell.ui, Language::Chinese);
			impl_->shell.pending_ui_rebuild = true;
			std::printf("[i18n-test] loaded=%s zh=%s en=%s name=%s fmt=%s fallback=%s persist=%s\n",
				loaded ? "ok" : "FAIL", zh_ok ? "ok" : "FAIL",
				en_ok ? "ok" : "FAIL", lang_name_ok ? "ok" : "FAIL",
				fmt_ok ? "ok" : "FAIL", fallback_ok ? "ok" : "FAIL",
				persist_ok ? "ok" : "FAIL");
			if (!loaded || !zh_ok || !en_ok || !lang_name_ok || !fmt_ok || !fallback_ok || !persist_ok)
				return 1;
		}
	}

	// 封面纹理缓存压测（仅冒烟测试 + MUSIC_UI_STRESS=1）：反复切页，
	// 专辑页每次都会重建全部专辑卡（含封面），切走时上一轮纹理才允许回收，
	// 正好覆盖「销毁后是否留下悬空纹理」这条路径。
	const char* stress_env = max_frames > 0 ? SDL_getenv("MUSIC_UI_STRESS") : nullptr;
	const bool ui_stress = stress_env && *stress_env == '1';
	int stress_step = 0;

	Uint64 previous = SDL_GetTicksNS();
	int frames = 0;
	// 帧耗时统计（MUSIC_LIB_PROFILE=1）：每秒打印一次帧数与最慢一帧，
	// 用来看大曲库滚动/重建是否掉帧。
	const bool profile_frames = SDL_getenv("MUSIC_LIB_PROFILE") != nullptr;
	Uint64 win_start = profile_frames ? SDL_GetTicks() : 0;
	int win_frames = 0;
	Uint64 win_max_ns = 0;
	while (impl_->running)
	{
		const Uint64 now = SDL_GetTicksNS();
		float delta = static_cast<float>(now - previous) / 1'000'000'000.0f;
		previous = now;
		if (delta <= 0.0f)
			delta = 1.0f / 60.0f;
		if (delta > 0.1f)
			delta = 0.1f;

		impl_->frame(delta);

		if (profile_frames)
		{
			const Uint64 cost = SDL_GetTicksNS() - now;
			if (cost > win_max_ns)
				win_max_ns = cost;
			if (++win_frames >= 30 || SDL_GetTicks() - win_start >= 1000)
			{
				std::fprintf(stderr, "[profile] %d frames, max %.1f ms\n",
					win_frames, static_cast<double>(win_max_ns) / 1'000'000.0);
				win_frames = 0;
				win_max_ns = 0;
				win_start = SDL_GetTicks();
			}
		}

		if (ui_stress && frames % 3 == 0)
		{
			static const Page cycle[] =
				{ Page::Albums, Page::Songs, Page::Artists, Page::Playlists,
				  Page::Settings, Page::ScanResults };
			switch_page(impl_->shell, cycle[(stress_step++) % 6]);
		}
		if (max_frames > 0 && ++frames >= max_frames)
			break;
	}
	if (max_frames > 0)
	{
		const music::audio::Snapshot snap = impl_->audio.snapshot();
		std::printf("[smoke] rendered %d frames\n", frames);
		std::printf("[smoke] audio %s %.0f/%.0f ms %s\n",
			music::audio::to_string(snap.state), snap.position_ms,
			snap.duration_ms, snap.title.c_str());
		if (ui_stress)
			std::printf("[smoke] cover textures %zu (limit %zu) evicted %zu\n",
				impl_->shell.cover_textures.size(), kMaxCoverTextures,
				impl_->shell.cover_evicted);
		std::fflush(stdout);
	}
	return 0;
}

} // namespace music::ui
