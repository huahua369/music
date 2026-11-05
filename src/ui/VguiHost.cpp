// VguiHost.cpp: vgui 窗口宿主实现（设计图 M2 主界面）。
//
#include "VguiHost.h"

#include "audio/AudioEngine.h"
#include "playback/PlayQueue.h"

#include <algorithm>
#include <cmath>
#include <cctype>
#include <ctime>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

#include <vgui/backend/vgui_sdl3.h>
#include <vgui/file_dialog.h>
#include <vgui/vgui.h>

#include <SDL3/SDL.h>

namespace music::ui {
namespace {

// 0xAARRGGBB —— 与 design-exports/04-design-tokens.png 对齐。
constexpr vgui_color kBackground  = 0xFF0F1218;
constexpr vgui_color kTopBar      = 0xFF12161E;
constexpr vgui_color kSideBar     = 0xFF141924;
constexpr vgui_color kPlayerBar   = 0xFF171C27;
constexpr vgui_color kCard        = 0xFF151A24;
constexpr vgui_color kText        = 0xFFE8EBF2;
constexpr vgui_color kMuted       = 0xFF98A2B6;
constexpr vgui_color kAccent      = 0xFF4C8DFF;
constexpr vgui_color kSelection   = 0xFF243B66;
constexpr vgui_color kBorder      = 0xFF232936;
constexpr vgui_color kTransparent = 0x00000000;  // PANEL：不绘制背景
constexpr vgui_color kInvisible   = 0x00FFFFFF;  // BUTTON：非 0 才覆盖主题底色，alpha=0 实现真透明
constexpr vgui_color kWhite       = 0xFFFFFFFF;

// 侧边栏一行的三部分。vgui 的 VGUI_BUTTON icon API 只支持 GPU 原生纹理，
// 程序化生成的 CPU 纹理不会绘制，但仍会预留 icon+gap 宽度，导致文字被推到
// 盒子中间却看不到图标。因此改用 PANEL + VGUI_IMAGE + LABEL 显式行布局：
// 图标一定能画出来，文字起点由布局精确控制。
struct NavRow
{
	vgui_widget* row   = nullptr;  // PANEL：点击目标 + 选中高亮
	vgui_widget* icon  = nullptr;  // VGUI_IMAGE
	vgui_widget* label = nullptr;  // VGUI_LABEL
};

// ---- 设计 token（来自 04-design-tokens.png）----
constexpr float kTopBarH    = 58.0f;
constexpr float kSideBarW   = 220.0f;
constexpr float kPlayerBarH = 92.0f;
constexpr float kContentPad = 28.0f;
constexpr float kRadiusCard  = 12.0f;
constexpr float kRadiusCover = 8.0f;

// ---- 程序图标（程序化生成，无需外部素材）----
// 蓝底圆角渐变 + 顶部高光 + 白色双八分音符，呼应强调色 #4C8DFF。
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

	const float S = static_cast<float>(size);
	const float aa = 1.5f / S; // 边缘羽化（约 1.5 像素，SDF 处于 [0,1] 归一化空间）

	// 渐变：顶部略亮的强调蓝 → 底部略深的强调蓝；音符为纯白。
	const float topR = 0x60 / 255.f, topG = 0x9d / 255.f, topB = 0xff / 255.f;
	const float botR = 0x2e / 255.f, botG = 0x6f / 255.f, botB = 0xe6 / 255.f;

	const float tilt = -0.38f;
	const float cr = std::cos(tilt), sr = std::sin(tilt);

	// 旋转椭球（音符头）有符号距离。
	auto ellip = [&](float x, float y, float cx, float cy, float rx, float ry) -> float {
		const float qx = x - cx, qy = y - cy;
		const float rxr = qx * cr + qy * sr;
		const float ryr = -qx * sr + qy * cr;
		const float sx = rxr / rx, sy = ryr / ry;
		return (std::sqrt(sx * sx + sy * sy) - 1.0f) * std::min(rx, ry);
	};
	// 线段（茎）有符号距离。
	auto seg = [&](float x, float y, float ax, float ay, float bx, float by, float th) -> float {
		const float pax = x - ax, pay = y - ay;
		const float bax = bx - ax, bay = by - ay;
		const float h = std::clamp((pax * bax + pay * bay) / (bax * bax + bay * bay + 1e-6f), 0.0f, 1.0f);
		const float dx = pax - bax * h, dy = pay - bay * h;
		return std::sqrt(dx * dx + dy * dy) - th;
	};
	// 圆角矩形（可旋转）有符号距离。
	auto rbox = [&](float x, float y, float cx, float cy, float hx, float hy, float r, float ang) -> float {
		const float qx = x - cx, qy = y - cy;
		const float ca = std::cos(ang), sa = std::sin(ang);
		const float rx = qx * ca + qy * sa, ry = -qx * sa + qy * ca;
		const float dx = std::fabs(rx) - hx + r;
		const float dy = std::fabs(ry) - hy + r;
		const float od = std::sqrt(std::max(dx, 0.0f) * std::max(dx, 0.0f) + std::max(dy, 0.0f) * std::max(dy, 0.0f));
		return std::min(std::max(dx, dy), 0.0f) + od - r;
	};

	// 音符几何（[0,1] 空间，y 向下）。
	const float h1x = 0.395f, h1y = 0.665f;   // 左音符头
	const float h2x = 0.625f, h2y = 0.575f;   // 右音符头（略高）
	const float hr_x = 0.082f, hr_y = 0.062f;
	const float s1x = h1x + 0.045f, s1top = 0.300f; // 左茎
	const float s2x = h2x + 0.045f, s2top = 0.232f; // 右茎
	const float stemW = 0.020f;
	const float bx = (s1x + s2x) * 0.5f, by = (s1top + s2top) * 0.5f;
	const float beamLen = std::sqrt((s2x - s1x) * (s2x - s1x) + (s2top - s1top) * (s2top - s1top));
	const float beamAng = std::atan2(s2top - s1top, s2x - s1x);
	const float beamH = 0.034f;

	uint8_t* pixels = static_cast<uint8_t*>(surf->pixels);
	const int pitch = surf->pitch;
	for (int py = 0; py < size; ++py)
	{
		for (int px = 0; px < size; ++px)
		{
			const float x = (px + 0.5f) / S;
			const float y = (py + 0.5f) / S;

			// 圆角方形底板：铺满画布，圆角处透明。
			const float tileD = rbox(x, y, 0.5f, 0.5f, 0.5f, 0.5f, 0.22f, 0.0f);
			const float alpha = std::clamp((aa - tileD) / (2.0f * aa), 0.0f, 1.0f);
			uint8_t* p = pixels + static_cast<ptrdiff_t>(py) * pitch + px * 4;
			if (alpha <= 0.0f)
			{
				std::memset(p, 0, 4);
				continue;
			}

			// 背景渐变 + 左上方高光。
			const float t = y;
			float r = topR + (botR - topR) * t;
			float g = topG + (botG - topG) * t;
			float b = topB + (botB - topB) * t;
			const float hl = std::max(0.0f, 1.0f - std::sqrt((x - 0.36f) * (x - 0.36f) + (y - 0.28f) * (y - 0.28f)) / 0.55f);
			r += (1.0f - r) * hl * 0.22f;
			g += (1.0f - g) * hl * 0.22f;
			b += (1.0f - b) * hl * 0.22f;

			// 音符（各部件取并集）。
			float d = ellip(x, y, h1x, h1y, hr_x, hr_y);
			d = std::min(d, ellip(x, y, h2x, h2y, hr_x, hr_y));
			d = std::min(d, seg(x, y, s1x, h1y, s1x, s1top, stemW));
			d = std::min(d, seg(x, y, s2x, h2y, s2x, s2top, stemW));
			d = std::min(d, rbox(x, y, bx, by, beamLen * 0.5f, beamH, 0.0f, beamAng));
			const float note = std::clamp((aa - d) / (2.0f * aa), 0.0f, 1.0f);

			r += (1.0f - r) * note;
			g += (1.0f - g) * note;
			b += (1.0f - b) * note;

			p[0] = static_cast<uint8_t>(std::clamp(r, 0.0f, 1.0f) * 255.0f);
			p[1] = static_cast<uint8_t>(std::clamp(g, 0.0f, 1.0f) * 255.0f);
			p[2] = static_cast<uint8_t>(std::clamp(b, 0.0f, 1.0f) * 255.0f);
			p[3] = static_cast<uint8_t>(alpha * 255.0f);
		}
	}
	SDL_UnlockSurface(surf);
	return surf;
}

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

// ---- 程序化字形（导航 + 播放控制，单色 + alpha，运行时由 tint 染色）----
struct Shell;  // 前置声明：下方生成函数仅按引用使用 Shell
enum class IconKind {
	Home, Songs, Albums, Artists, List, Queue, Settings, Plus,
	Shuffle, Prev, Play, Pause, Next, Repeat, Speaker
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

static float sd_circle(float x, float y, float cx, float cy, float r)
{
	return std::hypot(x - cx, y - cy) - r;
}
static float sd_box(float x, float y, float cx, float cy, float hx, float hy)
{
	const float dx = std::fabs(x - cx) - hx;
	const float dy = std::fabs(y - cy) - hy;
	const float ox = std::max(dx, 0.0f), oy = std::max(dy, 0.0f);
	return std::hypot(ox, oy) + std::min(std::max(dx, dy), 0.0f);
}
static float sd_box_rot(float x, float y, float cx, float cy, float hx, float hy, float ang)
{
	const float c = std::cos(-ang), s = std::sin(-ang);
	const float rx = (x - cx) * c - (y - cy) * s;
	const float ry = (x - cx) * s + (y - cy) * c;
	return sd_box(rx, ry, 0.0f, 0.0f, hx, hy);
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
			case IconKind::Home: {
				const float roof = sd_triangle(fx, fy, 3.0f, 11.0f, 12.0f, 3.0f, 21.0f, 11.0f);
				const float body = sd_box(fx, fy, 12.0f, 16.5f, 7.0f, 6.5f);
				d = std::min(roof, body);
				if (sd_box(fx, fy, 12.0f, 19.0f, 2.2f, 3.5f) < 0.0f)  // 门（镂空）
					d = 1e9f;
				break;
			}
			case IconKind::Songs: {
				const float head = sd_circle(fx, fy, 8.0f, 17.5f, 3.2f);
				const float stem = sd_seg(fx, fy, 10.6f, 17.0f, 10.6f, 5.0f, 1.2f);
				const float flag = sd_triangle(fx, fy, 10.6f, 5.0f, 15.5f, 7.6f, 10.6f, 9.6f);
				d = std::min({ head, stem, flag });
				break;
			}
			case IconKind::Albums: {
				if (sd_circle(fx, fy, 12.0f, 12.0f, 6.4f) < 0.0f)
					d = 1e9f;  // 内圈镂空
				else
					d = sd_circle(fx, fy, 12.0f, 12.0f, 9.0f);  // 外圈
				if (sd_circle(fx, fy, 12.0f, 12.0f, 1.5f) < 0.0f)
					d = sd_circle(fx, fy, 12.0f, 12.0f, 1.5f);  // 中心圆点
				break;
			}
			case IconKind::Artists: {
				const float head = sd_circle(fx, fy, 12.0f, 8.5f, 3.4f);
				float body = sd_circle(fx, fy, 12.0f, 21.0f, 6.6f);
				if (fy > 16.0f)
					body = 1e9f;  // 只取肩膀上半
				d = std::min(head, body);
				break;
			}
			case IconKind::List: {
				const float l1 = sd_box(fx, fy, 12.0f, 7.0f, 9.0f, 1.4f);
				const float l2 = sd_box(fx, fy, 12.0f, 12.0f, 9.0f, 1.4f);
				const float l3 = sd_box(fx, fy, 12.0f, 17.0f, 9.0f, 1.4f);
				d = std::min({ l1, l2, l3 });
				break;
			}
			case IconKind::Queue: {
				const float l1 = sd_box(fx, fy, 14.0f, 7.0f, 7.0f, 1.4f);
				const float l2 = sd_box(fx, fy, 14.0f, 12.0f, 7.0f, 1.4f);
				const float l3 = sd_box(fx, fy, 14.0f, 17.0f, 7.0f, 1.4f);
				const float tri = sd_triangle(fx, fy, 4.0f, 5.0f, 4.0f, 19.0f, 11.0f, 12.0f);
				d = std::min({ l1, l2, l3, tri });
				break;
			}
			case IconKind::Settings: {
				if (sd_circle(fx, fy, 12.0f, 12.0f, 5.0f) < 0.0f)
					d = 1e9f;  // 内孔
				else
					d = sd_circle(fx, fy, 12.0f, 12.0f, 8.0f);  // 外环
				float tooth = 1e9f;
				for (int i = 0; i < 8; ++i)
				{
					const float ang = i * 3.14159265f / 4.0f;
					tooth = std::min(tooth, sd_box_rot(fx, fy,
						12.0f + 9.4f * std::cos(ang), 12.0f + 9.4f * std::sin(ang),
						2.2f, 1.4f, ang));
				}
				d = std::min(d, tooth);
				break;
			}
			case IconKind::Plus: {
				const float v = sd_box(fx, fy, 12.0f, 12.0f, 1.6f, 7.0f);
				const float h = sd_box(fx, fy, 12.0f, 12.0f, 7.0f, 1.6f);
				d = std::min(v, h);
				break;
			}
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
			case IconKind::Speaker: {
				// 喇叭梯形 + 两道音波弧线。
				const float body = sd_box(fx, fy, 4.8f, 12.0f, 2.0f, 2.6f);
				const float top = sd_seg(fx, fy, 6.8f, 9.4f, 10.5f, 6.6f, 1.1f);
				const float bot = sd_seg(fx, fy, 6.8f, 14.6f, 10.5f, 17.4f, 1.1f);
				const float edge = sd_seg(fx, fy, 10.5f, 6.6f, 10.5f, 17.4f, 1.1f);
				float wave = 1e9f;
				if (fx > 11.0f)
				{
					const float w1 = std::fabs(sd_circle(fx, fy, 10.5f, 12.0f, 8.0f)) - 0.9f;
					const float w2 = std::fabs(sd_circle(fx, fy, 10.5f, 12.0f, 11.5f)) - 0.9f;
					wave = std::min(w1, w2);
				}
				d = std::min({ body, top, bot, edge, wave });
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
const char* kDemoPlaylists[] = { "我喜欢的音乐", "深夜电台", "通勤路上" };

enum class Page { Home, Songs, Albums, Artists, Playlists, Queue, Settings };
constexpr int kNavCount = 7;
const Page kNavPages[kNavCount] = {
	Page::Home, Page::Songs, Page::Albums, Page::Artists,
	Page::Playlists, Page::Queue, Page::Settings
};
const char* kNavLabels[kNavCount] = {
	"首页", "歌曲", "专辑", "艺术家", "歌单", "队列", "设置"
};

// ---- 前向声明（匿名命名空间内，解决定义顺序）----
struct Shell;
void switch_page(Shell& shell, Page page);

// 导航 / 链接 / 卡片 回调携带的上下文（分配一次，随进程生命周期存活）。
struct NavTarget  { Shell* shell; Page page; };
struct LinkTarget { Shell* shell; Page page; };
struct CardTarget { Shell* shell; std::string title; };
void rebuild_content(Shell& shell);
void build_sidebar_into(vgui_widget* body, Shell& shell);
void on_nav_click(vgui_widget* w, const vgui_event* e, void* user);
void on_link_click(vgui_widget* w, const vgui_event* e, void* user);
void on_card_click(vgui_widget* w, const vgui_event* e, void* user);
void on_simple_nav_click(vgui_widget* w, const vgui_event* e, void* user);
void on_new_playlist_click(vgui_widget* w, const vgui_event* e, void* user);

void configure_fontconfig()
{
#if defined(_WIN32)
	const char* base = SDL_GetBasePath();
	if (!base)
		return;

	std::error_code error;
	const std::filesystem::path conf =
		std::filesystem::path(base) / "fonts" / "fonts.conf";
	if (!std::filesystem::is_regular_file(conf, error))
		return;

	const std::string path = conf.string();
	_putenv_s("FONTCONFIG_FILE", path.c_str());
#endif
}

void apply_theme(vgui_context* ui)
{
	vgui_theme theme = {};
	theme.text = kText;
	theme.panel_bg = kBackground;
	theme.panel_border = kBorder;
	theme.button_bg = 0xFF1B2130;
	theme.button_hover = 0xFF242C3E;
	theme.button_active = 0xFF2C3548;
	theme.button_border = 0xFF2B3345;
	theme.accent = kAccent;
	theme.accent_hover = 0xFF6BA1FF;
	theme.track = 0xFF2A3242;
	theme.edit_bg = 0xFF10141C;
	theme.edit_selection = 0x804C8DFF;
	theme.scrollbar = 0xFF3A4357;
	theme.scrollbar_hover = 0xFF4B566D;
	theme.disabled = 0xFF8A93A6;
	theme.checkmark = kWhite;
	theme.switch_thumb = kWhite;
	theme.list_bg = 0xFF111621;
	theme.list_border = kBorder;
	theme.row_text = kText;
	theme.row_hover = 0xFF1E2532;
	theme.row_selected = kSelection;
	theme.row_selected_text = kWhite;
	theme.tree_guide = 0xFF2B3345;
	theme.menu_bg = 0xFF171C26;
	theme.menu_border = 0xFF2B3345;
	theme.menu_hover = 0xFF242C3E;
	theme.menu_disabled_text = 0xFF6C7689;
	theme.tooltip_bg = 0xFF171C26;
	theme.tooltip_border = 0xFF2B3345;
	theme.tooltip_text = kText;
	theme.modal_backdrop = 0xB0000000;
	theme.modal_bg = 0xFF171C26;
	theme.modal_border = 0xFF2B3345;
	theme.modal_danger = 0xFFE35656;
	theme.toast_bg = 0xFF171C26;
	theme.toast_border = 0xFF2B3345;
	theme.toast_text = kText;
	theme.toast_info = kAccent;
	theme.toast_success = 0xFF4CC38A;
	theme.toast_warning = 0xFFE0A23E;
	theme.toast_error = 0xFFE35656;
	vgui_context_set_theme(ui, &theme);
}

vgui_widget* add_label(vgui_widget* parent, const char* text, float size, vgui_color color)
{
	vgui_widget* label = vgui_widget_add(parent, VGUI_LABEL, text);
	vgui_widget_set_font_size(label, size);
	vgui_widget_set_text_color(label, color);
	return label;
}

// 主操作按钮：强调色填充 + 白字。
vgui_widget* add_primary_button(vgui_widget* parent, const char* text,
	vgui_event_fn fn, void* user)
{
	vgui_widget* button = vgui_widget_add(parent, VGUI_BUTTON, text);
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
	vgui_widget* button = vgui_widget_add(parent, VGUI_BUTTON, text);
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
	vgui_widget* button = vgui_widget_add(parent, VGUI_BUTTON, text);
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

// 一行导航 = PANEL(行布局) + 图标 + 文本。
// 子控件关闭输入，让点击直接命中 PANEL（否则 hit-test 会停在 IMAGE/LABEL 上）。
NavRow add_nav_row(vgui_widget* parent, const char* text, vgui_texture* icon,
	vgui_color text_color, vgui_color icon_color)
{
	NavRow r;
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

	if (icon)
	{
		r.icon = vgui_widget_add(r.row, VGUI_IMAGE, nullptr);
		vgui_widget_set_size(r.icon, 18.0f, 18.0f);
		vgui_image_set_texture(r.icon, icon);
		vgui_image_set_tint(r.icon, icon_color);
		// VGUI_IMAGE 默认带 theme.panel_border，会在图标外画一个小方框。
		vgui_widget_set_border(r.icon, kTransparent, 0.0f);
		vgui_widget_set_input_enabled(r.icon, 0);
	}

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

struct Shell {
	music::audio::AudioEngine* audio = nullptr;
	// 播放栏按钮：*_button 是 PANEL 点击区，*_icon 是其中的 VGUI_IMAGE。
	vgui_widget* play_button = nullptr;
	vgui_widget* play_icon = nullptr;
	vgui_widget* shuffle_icon = nullptr;
	vgui_widget* repeat_icon = nullptr;
	vgui_widget* now_playing = nullptr;
	vgui_widget* status = nullptr;
	vgui_widget* seek = nullptr;
	vgui_widget* time = nullptr;
	vgui_widget* volume = nullptr;
	vgui_widget* prev_button = nullptr;
	vgui_widget* next_button = nullptr;
	vgui_widget* shuffle_button = nullptr;
	vgui_widget* repeat_button = nullptr;

	vgui_widget* content = nullptr;
	vgui_widget* search_edit = nullptr;
	std::string search_query;
	Page current_page = Page::Home;
	NavRow nav_rows[kNavCount] = {};

	// 程序化字形纹理（创建一次，跨页面切换复用，不随控件销毁）。
	vgui_texture* nav_icons[kNavCount] = {};
	vgui_texture* playlist_icon = nullptr;
	vgui_texture* new_icon = nullptr;
	vgui_texture* icon_shuffle = nullptr;
	vgui_texture* icon_prev = nullptr;
	vgui_texture* icon_play = nullptr;
	vgui_texture* icon_pause = nullptr;
	vgui_texture* icon_next = nullptr;
	vgui_texture* icon_repeat = nullptr;
	vgui_texture* icon_speaker = nullptr;

	// 队列页专用控件（非队列页时置空，避免悬空引用）。
	vgui_widget* empty_card = nullptr;
	vgui_widget* queue_panel = nullptr;
	vgui_widget* queue_count = nullptr;
	vgui_widget* song_list = nullptr;

	music::playback::PlayQueue queue;
	std::vector<std::string> pending_paths;

	bool seeking = false;
	double pending_seek_ms = -1.0;
	Uint64 pending_seek_at = 0;
	Uint64 seek_hold_until = 0;
	double slider_duration_ms = -1.0;
	std::uint64_t shown_queue_revision = static_cast<std::uint64_t>(-1);
	std::size_t shown_current = music::playback::PlayQueue::npos;
	music::audio::PlayerState last_state = music::audio::PlayerState::Stopped;

	bool shuffle_on = false;
	bool repeat_on = false;

	std::string shown_title;
	std::string shown_status;
	std::string shown_time;
	int shown_play_icon = -1;  // 0=播放三角, 1=暂停双竖条；避免逐帧重设纹理
	std::string shown_queue_count;
	std::string notice;
	Uint64 notice_until = 0;
};

// 创建一次全部字形纹理（白字 + alpha，运行时由 image tint 染色）。
// 纹理随进程生命周期存活，跨页面切换复用，不随控件销毁。
static void create_icons(Shell& shell, vgui_context* ui)
{
	shell.nav_icons[0] = make_glyph_icon(ui, IconKind::Home);
	shell.nav_icons[1] = make_glyph_icon(ui, IconKind::Songs);
	shell.nav_icons[2] = make_glyph_icon(ui, IconKind::Albums);
	shell.nav_icons[3] = make_glyph_icon(ui, IconKind::Artists);
	shell.nav_icons[4] = make_glyph_icon(ui, IconKind::List);
	shell.nav_icons[5] = make_glyph_icon(ui, IconKind::Queue);
	shell.nav_icons[6] = make_glyph_icon(ui, IconKind::Settings);
	shell.playlist_icon = make_glyph_icon(ui, IconKind::List);
	shell.new_icon = make_glyph_icon(ui, IconKind::Plus);

	shell.icon_shuffle = make_glyph_icon(ui, IconKind::Shuffle);
	shell.icon_prev = make_glyph_icon(ui, IconKind::Prev);
	shell.icon_play = make_glyph_icon(ui, IconKind::Play);
	shell.icon_pause = make_glyph_icon(ui, IconKind::Pause);
	shell.icon_next = make_glyph_icon(ui, IconKind::Next);
	shell.icon_repeat = make_glyph_icon(ui, IconKind::Repeat);
	shell.icon_speaker = make_glyph_icon(ui, IconKind::Speaker);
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
		std::snprintf(buffer, sizeof(buffer), "%02lld:%02lld", minutes, seconds);
	return buffer;
}

void set_text(vgui_widget* widget, std::string& cache, const std::string& text)
{
	if (cache == text)
		return;
	cache = text;
	vgui_widget_set_text(widget, text.c_str());
}

void show_notice(Shell& shell, std::string text, Uint64 duration_ms = 2500)
{
	shell.notice = std::move(text);
	shell.notice_until = SDL_GetTicks() + duration_ms;
}

void play_queue_index(Shell& shell, std::size_t index)
{
	if (!shell.audio || index >= shell.queue.size())
		return;
	shell.queue.set_current(index);
	shell.audio->play_file(shell.queue.at(index).path);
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
			vgui_item_id item = vgui_list_add_item(shell.song_list,
				tracks[i].title.c_str(),
				reinterpret_cast<void*>(static_cast<std::uintptr_t>(i + 1)));
			vgui_list_set_item_detail(shell.song_list, item, tracks[i].path.c_str());
		}

		const bool has_tracks = !tracks.empty();
		vgui_widget_set_visible(shell.empty_card, has_tracks ? 0 : 1);
		vgui_widget_set_visible(shell.queue_panel, has_tracks ? 1 : 0);
		set_text(shell.queue_count, shell.shown_queue_count,
			std::to_string(tracks.size()) + " 首");
		shell.shown_current = music::playback::PlayQueue::npos;
	}

	const std::size_t current = shell.queue.current_index();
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

	if (shell.pending_seek_ms >= 0.0 && SDL_GetTicks() >= shell.pending_seek_at)
	{
		const double target = shell.pending_seek_ms;
		shell.pending_seek_ms = -1.0;
		shell.seek_hold_until = SDL_GetTicks() + 250;
		shell.audio->seek(target);
	}

	const music::audio::Snapshot snap = shell.audio->snapshot();

	set_text(shell.now_playing, shell.shown_title,
		snap.title.empty() ? "未在播放" : snap.title);

	std::string status;
	const bool notice_active =
		!shell.notice.empty() && SDL_GetTicks() < shell.notice_until;
	if (snap.state == music::audio::PlayerState::Error)
		status = snap.error.empty() ? "播放出错" : "错误：" + snap.error;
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

	const bool slider_active = shell.seeking || shell.pending_seek_ms >= 0.0 ||
		SDL_GetTicks() < shell.seek_hold_until;
	if (snap.duration_ms > 0.0)
	{
		if (std::fabs(shell.slider_duration_ms - snap.duration_ms) > 0.5)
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
	set_text(shell.time, shell.shown_time,
		format_time(shown_position) + " / " + format_time(snap.duration_ms));

	if (snap.state == music::audio::PlayerState::Ended &&
		shell.last_state != music::audio::PlayerState::Ended)
	{
		if (shell.repeat_on)
			play_queue_index(shell, shell.queue.current_index());
		else if (shell.queue.next())
			play_queue_index(shell, shell.queue.current_index());
	}
	shell.last_state = snap.state;
}

void pick_audio_file(Shell& shell)
{
	vgui::file_dialog_options options;
	options.title = "打开音频文件";
	options.accept_label = "打开";
	options.cancel_label = "取消";
	options.allow_many = true;
	options.filters = {
		{ "音频文件", "*.wav;*.mp3;*.flac" },
		{ "所有文件", "*" },
	};

	Shell* target = &shell;
	const bool shown = vgui::open_file(options,
		[target](const vgui::file_dialog_result& result)
		{
			if (result.failed())
			{
				show_notice(*target, "打开文件失败：" + result.error, 4000);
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

void on_play_click(vgui_widget* widget, const vgui_event* event, void* user)
{
	(void)widget;
	auto* shell = static_cast<Shell*>(user);
	if (!shell || !shell->audio || event->type != VGUI_EVENT_CLICK)
		return;

	const music::audio::PlayerState state = shell->audio->snapshot().state;
	if (state == music::audio::PlayerState::Stopped ||
		state == music::audio::PlayerState::Error)
	{
		if (!shell->queue.empty())
		{
			std::size_t index = shell->queue.current_index();
			if (index == music::playback::PlayQueue::npos)
				index = 0;
			play_queue_index(*shell, index);
			return;
		}
		pick_audio_file(*shell);
		return;
	}
	shell->audio->toggle_pause();
}

void on_prev_click(vgui_widget* widget, const vgui_event* event, void* user)
{
	(void)widget;
	auto* shell = static_cast<Shell*>(user);
	if (!shell || !shell->audio || event->type != VGUI_EVENT_CLICK)
		return;
	if (shell->queue.empty())
		return;

	if (!shell->queue.previous())
		shell->queue.set_current(0);
	play_queue_index(*shell, shell->queue.current_index());
}

void on_next_click(vgui_widget* widget, const vgui_event* event, void* user)
{
	(void)widget;
	auto* shell = static_cast<Shell*>(user);
	if (!shell || !shell->audio || event->type != VGUI_EVENT_CLICK)
		return;
	if (!shell->queue.next())
		return;
	play_queue_index(*shell, shell->queue.current_index());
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

void on_scan_click(vgui_widget* widget, const vgui_event* event, void* user)
{
	(void)widget;
	if (event->type != VGUI_EVENT_CLICK)
		return;
	show_notice(*static_cast<Shell*>(user), "曲库扫描将在曲库里程碑（M3）接入", 3000);
}

void on_seek_event(vgui_widget* widget, const vgui_event* event, void* user)
{
	auto* shell = static_cast<Shell*>(user);
	if (!shell || !shell->audio)
		return;

	if (event->type == VGUI_EVENT_MOUSE_DOWN)
	{
		shell->seeking = true;
		shell->pending_seek_ms = -1.0;
	}
	else if (event->type == VGUI_EVENT_MOUSE_UP && shell->seeking)
	{
		shell->seeking = false;
		shell->pending_seek_ms = -1.0;
		shell->seek_hold_until = SDL_GetTicks() + 250;
		shell->audio->seek(vgui_widget_get_value(widget));
	}
	else if (event->type == VGUI_EVENT_VALUE_CHANGED)
	{
		const double value = vgui_widget_get_value(widget);
		if (!shell->seeking)
		{
			shell->pending_seek_ms = value;
			shell->pending_seek_at = SDL_GetTicks() + 120;
		}
		const music::audio::Snapshot snap = shell->audio->snapshot();
		set_text(shell->time, shell->shown_time,
			format_time(value) + " / " + format_time(snap.duration_ms));
	}
}

void on_volume_value(vgui_widget* widget, float value, void* user)
{
	(void)widget;
	auto* shell = static_cast<Shell*>(user);
	if (shell && shell->audio)
		shell->audio->set_volume(value / 100.0f);
}

// ---- 页面切换 ----
void on_nav_click(vgui_widget* widget, const vgui_event* event, void* user)
{
	(void)widget;
	if (event->type != VGUI_EVENT_CLICK)
		return;
	NavTarget* t = static_cast<NavTarget*>(user);
	switch_page(*t->shell, t->page);
}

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
	show_notice(*t->shell, "专辑「" + t->title + "」（曲库 M3 接入后可查看）", 2500);
}

void on_simple_nav_click(vgui_widget* widget, const vgui_event* event, void* user)
{
	(void)widget;
	if (event->type != VGUI_EVENT_CLICK)
		return;
	Shell* shell = static_cast<Shell*>(user);
	switch_page(*shell, Page::Playlists);
}

void on_new_playlist_click(vgui_widget* widget, const vgui_event* event, void* user)
{
	(void)widget;
	if (event->type != VGUI_EVENT_CLICK)
		return;
	show_notice(*static_cast<Shell*>(user), "新建歌单将在 M4 接入", 2500);
}

void set_active_nav(Shell& shell)
{
	for (int i = 0; i < kNavCount; ++i)
	{
		const NavRow& r = shell.nav_rows[i];
		if (!r.row)
			continue;
		const bool active = (shell.current_page == kNavPages[i]);
		vgui_widget_set_background(r.row, active ? kSelection : kTransparent);
		vgui_widget_set_text_color(r.label, active ? kWhite : kText);
		if (r.icon)
			vgui_image_set_tint(r.icon, active ? kWhite : kMuted);
	}
}

void switch_page(Shell& shell, Page page)
{
	shell.current_page = page;
	set_active_nav(shell);
	rebuild_content(shell);
}

// 图标按钮的开关态：底色 + 字形 tint 一起切（不再有文字颜色可改）。
void style_toggle(vgui_widget* box, vgui_widget* icon, bool on)
{
	vgui_widget_set_background(box, on ? kAccent : kTransparent);
	if (icon)
		vgui_image_set_tint(icon, on ? kWhite : kMuted);
}

void on_toggle_click(vgui_widget* widget, const vgui_event* event, void* user)
{
	if (event->type != VGUI_EVENT_CLICK)
		return;
	auto* shell = static_cast<Shell*>(user);
	if (widget == shell->shuffle_button)
	{
		shell->shuffle_on = !shell->shuffle_on;
		style_toggle(widget, shell->shuffle_icon, shell->shuffle_on);
		show_notice(*shell, shell->shuffle_on ? "随机播放：开" : "随机播放：关", 1500);
	}
	else if (widget == shell->repeat_button)
	{
		shell->repeat_on = !shell->repeat_on;
		style_toggle(widget, shell->repeat_icon, shell->repeat_on);
		show_notice(*shell, shell->repeat_on ? "列表循环：开" : "列表循环：关", 1500);
	}
}

void on_search_text(vgui_widget* widget, const char* text, void* user)
{
	(void)widget;
	auto* shell = static_cast<Shell*>(user);
	shell->search_query = to_lower(std::string(text ? text : ""));
	if (shell->current_page == Page::Songs)
		rebuild_content(*shell);
}

void on_demo_activate(vgui_widget* widget, vgui_item_id item, void* user)
{
	auto* shell = static_cast<Shell*>(user);
	const char* title = vgui_list_get_item_text(widget, item);
	show_notice(*shell, std::string("示例曲目「") + (title ? title : "") +
		"」（曲库 M3 接入后可播放）", 2500);
}

void on_simple_activate(vgui_widget* widget, vgui_item_id item, void* user)
{
	auto* shell = static_cast<Shell*>(user);
	const char* text = vgui_list_get_item_text(widget, item);
	show_notice(*shell, std::string(text ? text : "") + "（M3/M4 接入）", 2000);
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

	CardTarget* ct = new CardTarget{ &shell, album.title };
	vgui_widget_on_event(card, on_card_click, ct);
	return card;
}

void add_table_row(vgui_widget* parent, const char* cols[4], bool header)
{
	vgui_widget* row = vgui_widget_add(parent, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(row, VGUI_LAYOUT_ROW);
	vgui_widget_set_align_items(row, VGUI_ALIGN_CENTER);
	vgui_widget_set_size(row, 0.0f, header ? 36.0f : 44.0f);
	vgui_widget_set_padding(row, 12.0f, 8.0f, 12.0f, 8.0f);
	vgui_widget_set_border(row, kBorder, 1.0f);

	auto col = [&](const char* text, float grow, float fixed, vgui_color color, float align)
	{
		vgui_widget* l = add_label(row, text, header ? 12.0f : 14.0f, color);
		if (fixed > 0.0f)
			vgui_widget_set_size(l, fixed, 0.0f);
		else
			vgui_widget_set_grow(l, grow);
		vgui_widget_set_text_align(l, align, 0.5f);
	};
	col(cols[0], 3.0f, 0.0f, header ? kMuted : kText, 0.0f);
	col(cols[1], 2.0f, 0.0f, kMuted, 0.0f);
	col(cols[2], 2.0f, 0.0f, kMuted, 0.0f);
	col(cols[3], 0.0f, 72.0f, kMuted, 1.0f);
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

void add_switch_row(vgui_widget* card, const char* label, bool default_on)
{
	vgui_widget* row = vgui_widget_add(card, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(row, VGUI_LAYOUT_ROW);
	vgui_widget_set_align_items(row, VGUI_ALIGN_CENTER);
	vgui_widget_set_justify(row, VGUI_JUSTIFY_SPACE_BETWEEN);
	vgui_widget_set_size(row, 0.0f, 44.0f);
	add_label(row, label, 14.0f, kText);
	vgui_widget* sw = vgui_widget_add(row, VGUI_SWITCH, nullptr);
	vgui_widget_set_size(sw, 44.0f, 24.0f);
	vgui_widget_set_value(sw, default_on ? 1.0f : 0.0f);
}

// ---- 页面构建 ----
void build_home(Shell& shell)
{
	vgui_widget* c = shell.content;
	add_label(c, greeting_now().c_str(), 24.0f, kText);
	add_label(c, "继续上次的聆听，或从曲库中挑一张专辑", 14.0f, kMuted);

	vgui_widget* rp_head = vgui_widget_add(c, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(rp_head, VGUI_LAYOUT_ROW);
	vgui_widget_set_align_items(rp_head, VGUI_ALIGN_CENTER);
	vgui_widget_set_size(rp_head, 0.0f, 32.0f);
	make_flat(rp_head);
	add_label(rp_head, "最近播放", 18.0f, kText);
	vgui_widget* spacer = vgui_widget_add(rp_head, VGUI_PANEL, nullptr);
	vgui_widget_set_grow(spacer, 1.0f);
	make_flat(spacer);
	LinkTarget* albums_target = new LinkTarget{ &shell, Page::Albums };
	add_link_button(rp_head, "查看全部", on_link_click, albums_target);

	vgui_widget* cards = vgui_widget_add(c, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(cards, VGUI_LAYOUT_ROW);
	vgui_widget_set_align_items(cards, VGUI_ALIGN_START);
	vgui_widget_set_gap(cards, 16.0f);
	for (const DemoAlbum& a : kDemoAlbums)
		make_album_card(cards, shell, a, 140.0f);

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

	vgui_widget* table = vgui_widget_add(c, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(table, VGUI_LAYOUT_COLUMN);
	vgui_widget_set_align_items(table, VGUI_ALIGN_STRETCH);
	vgui_widget_set_background(table, kCard);
	vgui_widget_set_rounding(table, kRadiusCard);
	vgui_widget_set_padding(table, 4.0f, 8.0f, 4.0f, 8.0f);
	const char* header[4] = { "标题", "艺术家", "专辑", "时长" };
	add_table_row(table, header, true);
	for (const DemoTrack& t : kDemoTracks)
	{
		const char* row[4] = { t.title, t.artist, t.album, t.duration };
		add_table_row(table, row, false);
	}
}

void build_songs(Shell& shell)
{
	vgui_widget* c = shell.content;
	add_label(c, "歌曲", 24.0f, kText);
	add_label(c, "示例数据：真实曲库、元数据与搜索将在 M3 接入", 13.0f, kMuted);

	vgui_widget* list = vgui_widget_add(c, VGUI_LIST, nullptr);
	vgui_widget_set_grow(list, 1.0f);
	vgui_list_set_selection_mode(list, VGUI_SELECTION_SINGLE);
	vgui_list_set_empty_text(list, "还没有歌曲");

	const std::string q = shell.search_query;
	for (const DemoTrack& t : kDemoTracks)
	{
		const std::string hay = to_lower(std::string(t.title) + t.artist + t.album);
		if (!q.empty() && hay.find(q) == std::string::npos)
			continue;
		std::string detail = std::string(t.artist) + " · " + t.album + " · " + t.duration;
		vgui_list_add_item(list, t.title, nullptr);
		vgui_list_set_item_detail(list,
			vgui_list_get_item_at(list, vgui_list_get_count(list) - 1),
			detail.c_str());
	}
	vgui_list_on_activate(list, on_demo_activate, &shell);
}

void build_albums(Shell& shell)
{
	vgui_widget* c = shell.content;
	add_label(c, "专辑", 24.0f, kText);
	add_label(c, "封面网格；点击专辑查看详情（M3 接入）", 13.0f, kMuted);

	vgui_widget* grid = vgui_widget_add(c, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(grid, VGUI_LAYOUT_WRAP);
	vgui_widget_set_align_items(grid, VGUI_ALIGN_START);
	vgui_widget_set_gap(grid, 16.0f);
	vgui_widget_set_grow(grid, 1.0f);
	for (const DemoAlbum& a : kDemoAlbums)
		make_album_card(grid, shell, a, 140.0f);
}

void build_artists(Shell& shell)
{
	vgui_widget* c = shell.content;
	add_label(c, "艺术家", 24.0f, kText);
	add_label(c, "艺术家列表；详情页在 M3 接入", 13.0f, kMuted);

	vgui_widget* list = vgui_widget_add(c, VGUI_LIST, nullptr);
	vgui_widget_set_grow(list, 1.0f);
	vgui_list_set_selection_mode(list, VGUI_SELECTION_SINGLE);
	vgui_list_set_empty_text(list, "暂无艺术家");
	std::vector<std::string> seen;
	for (const DemoAlbum& a : kDemoAlbums)
	{
		bool dup = false;
		for (const auto& s : seen) if (s == a.artist) { dup = true; break; }
		if (dup) continue;
		seen.push_back(a.artist);
		vgui_list_add_item(list, a.artist, nullptr);
	}
	vgui_list_on_activate(list, on_simple_activate, &shell);
}

void build_playlists(Shell& shell)
{
	vgui_widget* c = shell.content;
	add_label(c, "歌单", 24.0f, kText);
	add_label(c, "歌单管理（新建 / 编辑 / 收藏）将在 M4 接入", 13.0f, kMuted);

	vgui_widget* list = vgui_widget_add(c, VGUI_LIST, nullptr);
	vgui_widget_set_grow(list, 1.0f);
	vgui_list_set_selection_mode(list, VGUI_SELECTION_SINGLE);
	vgui_list_set_empty_text(list, "还没有歌单");
	for (const char* name : kDemoPlaylists)
		vgui_list_add_item(list, name, nullptr);
	vgui_list_on_activate(list, on_simple_activate, &shell);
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
	vgui_widget_set_size(queue_header, 0.0f, 28.0f);
	add_label(queue_header, "当前播放队列", 16.0f, kText);
	vgui_widget* qspacer = vgui_widget_add(queue_header, VGUI_PANEL, nullptr);
	vgui_widget_set_grow(qspacer, 1.0f);
	shell.queue_count = add_label(queue_header, "0 首", 12.0f, kMuted);

	shell.song_list = vgui_widget_add(queue_panel, VGUI_LIST, nullptr);
	vgui_widget_set_grow(shell.song_list, 1.0f);
	vgui_list_set_selection_mode(shell.song_list, VGUI_SELECTION_SINGLE);
	vgui_list_set_empty_text(shell.song_list, "队列为空");
	vgui_list_on_activate(shell.song_list, on_song_activate, &shell);

	update_queue_view(shell);
}

void build_settings(Shell& shell)
{
	vgui_widget* c = shell.content;
	add_label(c, "设置", 24.0f, kText);
	add_label(c, "部分选项为占位；持久化与完整设置页在 M7 接入", 13.0f, kMuted);

	vgui_widget* appear = add_section_card(c, "外观");
	add_switch_row(appear, "暗色主题", true);
	add_switch_row(appear, "减少动画", false);

	vgui_widget* playback = add_section_card(c, "播放");
	add_switch_row(playback, "交叉淡化", false);
	add_switch_row(playback, "睡眠定时", false);

	vgui_widget* about = add_section_card(c, "关于");
	add_label(about, "music — 本地音乐播放器", 14.0f, kText);
	add_label(about, "基于 SDL3 · vgui · C++23", 12.0f, kMuted);
	add_label(about, "设计稿：主页 / 全屏播放 / 设置（2026-11-05）", 12.0f, kMuted);
}

void rebuild_content(Shell& shell)
{
	// 离开队列页时置空引用，避免 refresh_player 访问已销毁控件。
	// 同时重置队列视图修订号：content 被清空后控件已销毁，回到队列页时必须
	// 重新填充列表，否则 update_queue_view 会因 revision 未变而跳过重填。
	shell.song_list = nullptr;
	shell.queue_panel = nullptr;
	shell.queue_count = nullptr;
	shell.empty_card = nullptr;
	shell.shown_queue_revision = static_cast<std::uint64_t>(-1);
	shell.shown_current = music::playback::PlayQueue::npos;

	vgui_widget_clear(shell.content);
	switch (shell.current_page)
	{
	case Page::Home:      build_home(shell);   break;
	case Page::Songs:     build_songs(shell);  break;
	case Page::Albums:    build_albums(shell); break;
	case Page::Artists:   build_artists(shell);break;
	case Page::Playlists: build_playlists(shell); break;
	case Page::Queue:     build_queue(shell);  break;
	case Page::Settings:  build_settings(shell); break;
	}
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

	add_label(top, "music", 20.0f, kText);
	add_label(top, "本地音乐库", 13.0f, kMuted);

	vgui_widget* search = vgui_widget_add(top, VGUI_EDIT, nullptr);
	vgui_widget_set_grow(search, 1.0f);
	vgui_widget_set_size(search, 0.0f, 34.0f);
	vgui_widget_set_max_size(search, 360.0f, 0.0f);
	vgui_widget_set_rounding(search, 8.0f);
	vgui_widget_set_background(search, 0xFF10141C);
	vgui_edit_set_placeholder(search, "搜索歌曲、专辑、艺术家…");
	vgui_widget_on_text(search, on_search_text, &shell);
	shell.search_edit = search;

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
		NavRow r = add_nav_row(side, kNavLabels[i], shell.nav_icons[i], kText, kMuted);
		NavTarget* t = new NavTarget{ &shell, kNavPages[i] };
		vgui_widget_on_event(r.row, on_nav_click, t);
		shell.nav_rows[i] = r;
	}

	add_section_label(side, "我的歌单");
	for (const char* name : kDemoPlaylists)
	{
		NavRow r = add_nav_row(side, name, shell.playlist_icon, kText, kMuted);
		vgui_widget_on_event(r.row, on_simple_nav_click, &shell);
	}

	// 撑开剩余高度的占位面板也要去掉默认底色/边框，否则会出现一块深色方块。
	vgui_widget* spacer = vgui_widget_add(side, VGUI_PANEL, nullptr);
	vgui_widget_set_grow(spacer, 1.0f);
	vgui_widget_set_background(spacer, kTransparent);
	vgui_widget_set_border(spacer, kTransparent, 0.0f);

	// “+ 新建歌单”：描边按钮，图标与文本同上方导航行左对齐（文本不再自带 "+"）。
	NavRow new_pl = add_nav_row(side, "新建歌单", shell.new_icon, kAccent, kAccent);
	vgui_widget_set_border(new_pl.row, kAccent, 1.0f);
	vgui_widget_on_event(new_pl.row, on_new_playlist_click, &shell);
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

void build_player_bar(vgui_context* ui, Shell& shell)
{
	vgui_widget* root = vgui_root(ui);
	vgui_widget* bar = vgui_widget_add(root, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(bar, VGUI_LAYOUT_ROW);
	vgui_widget_set_align_items(bar, VGUI_ALIGN_CENTER);
	vgui_widget_set_size(bar, 0.0f, kPlayerBarH);
	vgui_widget_set_padding(bar, 18.0f, 0.0f, 18.0f, 0.0f);
	vgui_widget_set_gap(bar, 14.0f);
	vgui_widget_set_background(bar, kPlayerBar);

	vgui_widget* cover = vgui_widget_add(bar, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(cover, VGUI_LAYOUT_COLUMN);
	vgui_widget_set_align_items(cover, VGUI_ALIGN_CENTER);
	vgui_widget_set_justify(cover, VGUI_JUSTIFY_CENTER);
	vgui_widget_set_size(cover, 56.0f, 56.0f);
	vgui_widget_set_background(cover, 0xFF233046);
	vgui_widget_set_rounding(cover, kRadiusCover);
	add_label(cover, "♪", 24.0f, kAccent);

	vgui_widget* info = vgui_widget_add(bar, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(info, VGUI_LAYOUT_COLUMN);
	vgui_widget_set_align_items(info, VGUI_ALIGN_START);
	vgui_widget_set_justify(info, VGUI_JUSTIFY_CENTER);
	vgui_widget_set_grow(info, 1.0f);
	vgui_widget_set_gap(info, 4.0f);
	// PANEL 默认带 theme.panel_bg，会在播放栏上盖出一块黑框。
	vgui_widget_set_background(info, kTransparent);
	vgui_widget_set_border(info, kTransparent, 0.0f);
	shell.now_playing = add_label(info, "未在播放", 15.0f, kText);
	shell.status = add_label(info, "选择一首歌曲开始", 12.0f, kMuted);

	shell.seek = vgui_widget_add(bar, VGUI_SLIDER, nullptr);
	vgui_widget_set_size(shell.seek, 250.0f, 20.0f);
	vgui_widget_set_range(shell.seek, 0.0f, 1.0f);
	vgui_widget_set_step(shell.seek, 0.0f);
	vgui_widget_set_value(shell.seek, 0.0f);
	vgui_widget_set_accent(shell.seek, kAccent);
	vgui_widget_on_event(shell.seek, on_seek_event, &shell);

	shell.time = add_label(bar, "00:00 / 00:00", 12.0f, kMuted);
	vgui_widget_set_size(shell.time, 112.0f, 20.0f);
	vgui_widget_set_text_align(shell.time, 0.5f, 0.5f);

	constexpr float kCtrlBox = 36.0f;   // 两侧控制按钮：正方形点击区
	constexpr float kCtrlGlyph = 20.0f;
	constexpr float kPlayBox = 44.0f;   // 中央播放：蓝色圆形主按钮
	constexpr float kPlayGlyph = 22.0f;

	IconButton shuffle = add_icon_button(bar, shell.icon_shuffle,
		kCtrlBox, kCtrlBox, kCtrlGlyph, kTransparent, kMuted, 8.0f);
	shell.shuffle_button = shuffle.box;
	shell.shuffle_icon = shuffle.icon;
	vgui_widget_on_event(shuffle.box, on_toggle_click, &shell);

	IconButton prev = add_icon_button(bar, shell.icon_prev,
		kCtrlBox, kCtrlBox, kCtrlGlyph, kTransparent, kText, 8.0f);
	shell.prev_button = prev.box;
	vgui_widget_on_event(prev.box, on_prev_click, &shell);

	IconButton play = add_icon_button(bar, shell.icon_play,
		kPlayBox, kPlayBox, kPlayGlyph, kAccent, kWhite, kPlayBox * 0.5f);
	shell.play_button = play.box;
	shell.play_icon = play.icon;
	vgui_widget_on_event(play.box, on_play_click, &shell);

	IconButton next = add_icon_button(bar, shell.icon_next,
		kCtrlBox, kCtrlBox, kCtrlGlyph, kTransparent, kText, 8.0f);
	shell.next_button = next.box;
	vgui_widget_on_event(next.box, on_next_click, &shell);

	IconButton repeat = add_icon_button(bar, shell.icon_repeat,
		kCtrlBox, kCtrlBox, kCtrlGlyph, kTransparent, kMuted, 8.0f);
	shell.repeat_button = repeat.box;
	shell.repeat_icon = repeat.icon;
	vgui_widget_on_event(repeat.box, on_toggle_click, &shell);

	// 音量：喇叭图标取代「音量」文字标签，与整排图标按钮保持一致。
	vgui_widget* vol_icon = vgui_widget_add(bar, VGUI_IMAGE, nullptr);
	vgui_widget_set_size(vol_icon, 18.0f, 18.0f);
	vgui_image_set_texture(vol_icon, shell.icon_speaker);
	vgui_image_set_tint(vol_icon, kMuted);
	vgui_widget_set_border(vol_icon, kTransparent, 0.0f);
	vgui_widget_set_input_enabled(vol_icon, 0);
	shell.volume = vgui_widget_add(bar, VGUI_SLIDER, nullptr);
	vgui_widget_set_size(shell.volume, 96.0f, 20.0f);
	vgui_widget_set_range(shell.volume, 0.0f, 100.0f);
	vgui_widget_set_step(shell.volume, 1.0f);
	vgui_widget_set_value(shell.volume, 80.0f);
	vgui_widget_set_accent(shell.volume, kAccent);
	vgui_widget_on_value(shell.volume, on_volume_value, &shell);
}

void build_layout(vgui_context* ui, Shell& shell)
{
	vgui_widget* root = vgui_root(ui);
	vgui_widget_set_layout(root, VGUI_LAYOUT_COLUMN);
	vgui_widget_set_align_items(root, VGUI_ALIGN_STRETCH);
	vgui_widget_set_gap(root, 0.0f);
	vgui_widget_set_background(root, kBackground);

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
	shell.content = content;

	build_player_bar(ui, shell);

	set_active_nav(shell);
	rebuild_content(shell);
}

} // namespace

struct VguiHost::Impl {
	app_mgr* app = nullptr;
	font_familys_t* fonts = nullptr;
	ovg_ctx_cb* commands = nullptr;
	rvg_t* canvas = nullptr;
	os_window* window = nullptr;
	vgui_context* ui = nullptr;
	Shell shell;
	music::audio::AudioEngine audio;
	int width = 0;
	int height = 0;
	bool running = false;

	~Impl() { destroy(); }

	static int on_key(vgui_context* ctx, int key, int down, int mods, void* user)
	{
		(void)ctx;
		auto* self = static_cast<Impl*>(user);
		if (!self || !down)
			return 0;

		if ((mods & VGUI_MOD_CTRL) && (key == 'O' || key == 'o'))
		{
			pick_audio_file(self->shell);
			return 1;
		}
		if ((mods & VGUI_MOD_CTRL) && (key == 'F' || key == 'f'))
		{
			if (self->ui && self->shell.search_edit)
				vgui_set_focus(self->ui, self->shell.search_edit);
			return 1;
		}
		if ((mods & VGUI_MOD_CTRL) && (key == 'Q' || key == 'q'))
		{
			self->running = false;
			return 1;
		}
		return 0;
	}

	void destroy()
	{
		running = false;
		audio.shutdown();
		if (!app)
			return;

		app->wait_gpu();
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
		if (!vgpu_acquire_swapchain(app->vgctx, fbo, 1, true))
			return;

		const int w = static_cast<int>(fbo->display_size.x);
		const int h = static_cast<int>(fbo->display_size.y);
		if (w <= 0 || h <= 0)
			return;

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

		vgui_update(ui, delta);
		refresh_player(shell);

		commands->clear(canvas);
		commands->reset_clip(canvas, 1);
		vgui_draw(ui, commands, canvas);

		draw_datas_cx drawable;
		drawable.set(fbo);
		drawable.add(canvas);
		drawable.render(app->vgctx);
	}
};

VguiHost::VguiHost() : impl_(std::make_unique<Impl>()) {}

VguiHost::~VguiHost() = default;

bool VguiHost::create(const char* title, int width, int height)
{
	if (!impl_ || impl_->app)
		return false;

	Impl& self = *impl_;

	configure_fontconfig();

	self.app = new app_mgr();
	self.app->set_msaa_samples(8);

	self.fonts = new_font_family(self.app->font_ctx,
		"Microsoft YaHei UI,Microsoft YaHei,Segoe UI,Tahoma,Arial", nullptr);

	self.commands = new_ctx_cb();
	if (self.commands)
		self.canvas = self.commands->new_rvg(self.commands->ac);

	if (!self.fonts || !self.commands || !self.canvas)
	{
		std::fprintf(stderr, "vgui host: failed to create font/render context\n");
		self.destroy();
		return false;
	}

	if (!self.app->init_gpu(true) && !self.app->init_gpu(false))
	{
		std::fprintf(stderr, "vgui host: failed to create GPU device: %s\n", SDL_GetError());
		self.destroy();
		return false;
	}

	self.window = self.app->create(title, width, height, ef_default, true);
	if (!self.window)
	{
		std::fprintf(stderr, "vgui host: failed to create window\n");
		self.destroy();
		return false;
	}

	apply_app_icon(self.window);

	self.width = width;
	self.height = height;
	self.ui = vgui_create(self.fonts, 15.0f);
	if (!self.ui)
	{
		std::fprintf(stderr, "vgui host: failed to create vgui context\n");
		self.destroy();
		return false;
	}

	apply_theme(self.ui);
	vgui_context_set_size(self.ui, width, height);
	self.shell.audio = &self.audio;
	create_icons(self.shell, self.ui);
	build_layout(self.ui, self.shell);
	vgui_context_add_key_handler(self.ui, &Impl::on_key, &self);

	if (self.audio.initialize())
	{
		self.audio.set_volume(0.8f);
	}
	else
	{
		show_notice(self.shell, "音频设备初始化失败：" + self.audio.last_error(), 6000);
	}

	self.window->viewport->ui = self.ui;
	self.running = true;
	return true;
}

void VguiHost::play_file(const std::string& path)
{
	if (!impl_ || path.empty())
		return;
	impl_->audio.play_file(path);
}

int VguiHost::run(int max_frames)
{
	if (!impl_ || !impl_->running)
		return 1;

	Uint64 previous = SDL_GetTicksNS();
	int frames = 0;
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
		std::fflush(stdout);
	}
	return 0;
}

} // namespace music::ui
