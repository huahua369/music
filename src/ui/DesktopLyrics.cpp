// DesktopLyrics.cpp: 桌面歌词浮层的窗口、命中测试与自绘实现。
//
// 渲染路线：复用 vgui/SDL3 的多窗口能力。每个窗口有自己的 vgui_context 和
// rvg_t，主窗口与浮层在同一帧里各录制一份 draw list，再由一次
// vgpu_render_frame() 分别提交到各自的 swapchain。
//
// 透明与穿透：
//   - 窗口使用 SDL_WINDOW_TRANSPARENT（Vulkan 走预乘 alpha 合成）。
//   - 子类化 HWND 处理 WM_NCHITTEST：锁定时文字区域返回 HTTRANSPARENT，
//     只有右上角锁按钮返回 HTCLIENT；解锁后文字区域返回 HTCAPTION，
//     由系统原生拖动窗口。
#include "DesktopLyrics.h"

#include "library/Lyrics.h"

#include <SDL3/SDL.h>
#include <vgui/backend/vgui_sdl3.h>
#include <vgui/vgui.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <windowsx.h>
#endif

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace music::ui {
namespace {

constexpr int kWindowWidth = 960;    // 逻辑点，实际像素由 DPI 缩放
constexpr int kWindowHeight = 168;
constexpr float kPi = 3.14159265358979323846f;

constexpr std::uint32_t kBaseText = 0xE8FFFFFF;
constexpr std::uint32_t kBaseTextDim = 0xC8FFFFFF;
constexpr std::uint32_t kNextText = 0xA8FFFFFF;
constexpr std::uint32_t kHintText = 0x8CFFFFFF;
constexpr std::uint32_t kShadow = 0x9E000000;

struct Rgb {
	float r, g, b;
};

Rgb unpack_rgb(std::uint32_t color)
{
	return Rgb{
		static_cast<float>((color >> 16) & 0xFFu) / 255.0f,
		static_cast<float>((color >> 8) & 0xFFu) / 255.0f,
		static_cast<float>(color & 0xFFu) / 255.0f,
	};
}

bool blank_text(const std::string& text)
{
	for (const unsigned char c : text)
		if (!std::isspace(c))
			return false;
	return true;
}

bool point_on_display(int x, int y)
{
	int count = 0;
	SDL_DisplayID* displays = SDL_GetDisplays(&count);
	if (!displays)
		return false;
	bool found = false;
	for (int i = 0; i < count && !found; ++i)
	{
		SDL_Rect bounds{};
		if (SDL_GetDisplayBounds(displays[i], &bounds) &&
			x >= bounds.x && x < bounds.x + bounds.w &&
			y >= bounds.y && y < bounds.y + bounds.h)
			found = true;
	}
	SDL_free(displays);
	return found;
}

struct DisplayLine {
	double time_ms = 0.0;
	std::string text;
};

// 同一时间戳的原文 / 译文合并成一行，桌面歌词一次只显示一行，避免翻译
// 行把当前行顶掉。空行（间奏）直接忽略，当前行会自然延续到下一句。
void normalize_lines(const music::library::Lyrics& lyrics,
	std::vector<DisplayLine>& out)
{
	out.clear();
	out.reserve(lyrics.lines.size());
	for (const music::library::LyricLine& line : lyrics.lines)
	{
		if (blank_text(line.text))
			continue;
		if (!out.empty() &&
			std::fabs(line.time_ms - out.back().time_ms) < 1.0)
		{
			if (line.text != out.back().text)
				out.back().text += "  " + line.text;
			continue;
		}
		out.push_back(DisplayLine{ line.time_ms, line.text });
	}
}

void draw_text(vgui_widget* widget, ovg_ctx_cb* cb, rvg_t* vg,
	const std::string& text, float x, float y, float width, float height,
	std::uint32_t color, float align_x, float font_size)
{
	if (text.empty() || width <= 0.5f || height <= 0.5f || color == 0)
		return;
	vgui_custom_draw_text_sized(widget, cb, vg, text.c_str(), x, y,
		width, height, color, align_x, 0.5f, font_size);
}

void draw_text_shadow(vgui_widget* widget, ovg_ctx_cb* cb, rvg_t* vg,
	const std::string& text, float x, float y, float width, float height,
	std::uint32_t color, float align_x, float font_size, float scale)
{
	const float offset = 1.6f * scale;
	draw_text(widget, cb, vg, text, x + offset, y + offset,
		width + offset * 2.0f, height, kShadow, align_x, font_size);
	draw_text(widget, cb, vg, text, x, y, width, height, color,
		align_x, font_size);
}

// 把字体缩到能放进可用宽度；已经放得下就保持基准字号。
float fit_font(vgui_widget* widget, const std::string& text, float base_size,
	float min_size, float max_width)
{
	if (text.empty() || max_width <= 1.0f)
		return base_size;
	float size = base_size;
	float width = vgui_widget_measure_text_sized(widget, text.c_str(), size);
	if (width > max_width && width > 0.0f)
		size = std::max(min_size, size * max_width / width);
	return size;
}

void draw_lock_icon(ovg_ctx_cb* cb, rvg_t* vg, float cx, float cy,
	float size, bool locked, float alpha)
{
	// 锁体
	cb->new_path(vg);
	cb->rounded_rectangle(vg, cx - size * 0.56f, cy - size * 0.02f,
		size * 1.12f, size * 0.82f, size * 0.16f);
	cb->set_source_rgba(vg, 1.0f, 1.0f, 1.0f, alpha);
	cb->fill(vg);

	// 锁梁：锁定时居中，解锁时向右上偏移，留出开口。
	const float shackle_cx = cx + (locked ? 0.0f : size * 0.34f);
	cb->new_path(vg);
	cb->arc(vg, shackle_cx, cy - size * 0.04f, size * 0.38f,
		kPi, kPi * (locked ? 2.0f : 1.72f));
	cb->set_line_width(vg, size * 0.14f);
	cb->set_line_cap(vg, 1);   // round
	cb->set_source_rgba(vg, 1.0f, 1.0f, 1.0f, alpha);
	cb->stroke(vg);

	// 钥匙孔
	cb->new_path(vg);
	cb->arc(vg, cx, cy + size * 0.20f, size * 0.09f, 0.0f, kPi * 2.0f);
	cb->set_source_rgba(vg, 0.08f, 0.10f, 0.14f, alpha * 0.9f);
	cb->fill(vg);
	cb->new_path(vg);
	cb->rectangle(vg, cx - size * 0.045f, cy + size * 0.20f,
		size * 0.09f, size * 0.20f);
	cb->set_source_rgba(vg, 0.08f, 0.10f, 0.14f, alpha * 0.9f);
	cb->fill(vg);
}

} // namespace

struct DesktopLyrics::Impl {
	app_mgr* app = nullptr;
	font_familys_t* fonts = nullptr;
	ovg_ctx_cb* commands = nullptr;
	os_window* window = nullptr;
	vgui_context* ui = nullptr;
	rvg_t* canvas = nullptr;
	vgui_widget* custom = nullptr;

	bool enabled = false;
	bool locked = true;
	int saved_x = -32000;
	int saved_y = -32000;

	int last_width = 0;
	int last_height = 0;
	float ui_scale = 1.0f;

	std::string track_path;
	std::string track_title;
	music::library::Lyrics lyrics;
	std::vector<DisplayLine> lines;
	std::size_t active = 0;
	float progress = 0.0f;
	std::uint32_t accent = 0xFF5B9CFF;

	// 自绘时缓存的锁按钮矩形（物理像素），WM_NCHITTEST 用它做命中测试。
	float button_x = 0.0f;
	float button_y = 0.0f;
	float button_w = 0.0f;
	float button_h = 0.0f;

#ifdef _WIN32
	HWND hwnd = nullptr;
	WNDPROC old_proc = nullptr;
	static std::unordered_map<HWND, Impl*> wnd_map;

	static LRESULT CALLBACK overlay_wnd_proc(HWND hwnd, UINT msg,
		WPARAM wparam, LPARAM lparam)
	{
		Impl* self = nullptr;
		if (const auto it = wnd_map.find(hwnd); it != wnd_map.end())
			self = it->second;

		if (self && msg == WM_NCHITTEST)
		{
			POINT pt{ GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam) };
			ScreenToClient(hwnd, &pt);
			return self->hit_test(pt.x, pt.y);
		}
		if (self && msg == WM_MOUSEACTIVATE)
			return MA_NOACTIVATE;

		WNDPROC old = self ? self->old_proc : nullptr;
		if (msg == WM_NCDESTROY && self)
		{
			self->hwnd = nullptr;
			self->old_proc = nullptr;
			wnd_map.erase(hwnd);
		}
		if (old)
			return CallWindowProcW(old, hwnd, msg, wparam, lparam);
		return DefWindowProcW(hwnd, msg, wparam, lparam);
	}

	LRESULT hit_test(int x, int y) const
	{
		// 初次绘制前按钮矩形还没缓存，按窗口尺寸现算一份。
		float bx = button_x, by = button_y, bw = button_w, bh = button_h;
		if (bw <= 0.0f)
		{
			RECT rc{};
			GetClientRect(hwnd, &rc);
			const float s = ui_scale > 0.0f ? ui_scale
				: static_cast<float>(GetDpiForWindow(hwnd)) / 96.0f;
			const float margin = 10.0f * s;
			bw = 28.0f * s;
			bh = 28.0f * s;
			bx = static_cast<float>(rc.right) - margin - bw;
			by = margin;
		}
		if (x >= bx && x <= bx + bw && y >= by && y <= by + bh)
			return HTCLIENT;
		return locked ? HTTRANSPARENT : HTCAPTION;
	}
#endif

	~Impl() { destroy(); }

	void destroy()
	{
		if (!app && !ui && !canvas)
			return;

		if (window && window->viewport && window->viewport->ui == ui)
			window->viewport->ui = nullptr;
		if (ui)
		{
			vgui_destroy(ui);
			ui = nullptr;
		}
#ifdef _WIN32
		if (hwnd)
		{
			if (old_proc)
				SetWindowLongPtrW(hwnd, GWLP_WNDPROC,
					reinterpret_cast<LONG_PTR>(old_proc));
			wnd_map.erase(hwnd);
			hwnd = nullptr;
			old_proc = nullptr;
		}
#endif
		if (commands && canvas)
		{
			commands->destroy_rvg(canvas);
			canvas = nullptr;
		}
		if (app && window)
		{
			app->destroy(window->id);
			window = nullptr;
		}
		custom = nullptr;
		app = nullptr;
		fonts = nullptr;
		commands = nullptr;
	}

	void compute_button_rect(float width, float scale)
	{
		const float margin = 10.0f * scale;
		button_w = 28.0f * scale;
		button_h = 28.0f * scale;
		button_x = width - margin - button_w;
		button_y = margin;
	}

	bool create()
	{
		if (!app || !fonts || !commands)
			return false;

		window = app->create2("桌面歌词", 0, 0, kWindowWidth, kWindowHeight,
			ef_borderless | ef_transparent | ef_utility | ef_vulkan, nullptr);
		if (!window || !window->window)
		{
			std::fprintf(stderr, "[desktop-lyrics] create window failed: %s\n",
				SDL_GetError());
			return false;
		}

		SDL_SetWindowAlwaysOnTop(window->window, true);
		SDL_SetWindowFocusable(window->window, false);
		SDL_SetWindowResizable(window->window, false);

#ifdef _WIN32
		hwnd = static_cast<HWND>(SDL_GetPointerProperty(
			SDL_GetWindowProperties(window->window),
			SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));
		if (hwnd)
		{
			wnd_map[hwnd] = this;
			old_proc = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(hwnd,
				GWLP_WNDPROC,
				reinterpret_cast<LONG_PTR>(&Impl::overlay_wnd_proc)));
		}
#endif

		ui = vgui_create(fonts, 26.0f);
		if (!ui)
		{
			std::fprintf(stderr, "[desktop-lyrics] vgui_create failed\n");
			destroy();
			return false;
		}
		canvas = commands->new_rvg(commands->ac);
		if (!canvas)
		{
			std::fprintf(stderr, "[desktop-lyrics] new_rvg failed\n");
			destroy();
			return false;
		}

		vgui_widget* root = vgui_root(ui);
		vgui_widget_set_layout(root, VGUI_LAYOUT_COLUMN);
		vgui_widget_set_align_items(root, VGUI_ALIGN_STRETCH);
		vgui_widget_set_background(root, 0x00000000);
		vgui_widget_set_border(root, 0x00000000, 0.0f);
		vgui_widget_set_padding(root, 0.0f, 0.0f, 0.0f, 0.0f);
		vgui_widget_set_gap(root, 0.0f);

		custom = vgui_widget_add(root, VGUI_CUSTOM, nullptr);
		vgui_widget_set_size(custom, 0.0f, 0.0f);
		vgui_widget_set_grow(custom, 1.0f);
		vgui_widget_set_background(custom, 0x00000000);
		vgui_widget_set_border(custom, 0x00000000, 0.0f);
		vgui_custom_set_draw(custom, &Impl::on_draw, this);
		vgui_custom_set_event(custom, &Impl::on_event, this);
		vgui_custom_set_clip_content(custom, 1);
		vgui_widget_set_cursor(custom, VGUI_CURSOR_HAND);

		window->viewport->ui = ui;
		last_width = 0;
		last_height = 0;
		SDL_HideWindow(window->window);
		return true;
	}

	void apply_default_position()
	{
		if (!window || !window->window)
			return;
		SDL_Rect bounds{};
		if (!SDL_GetDisplayUsableBounds(SDL_GetPrimaryDisplay(), &bounds))
		{
			int w = kWindowWidth, h = kWindowHeight;
			SDL_GetWindowSize(window->window, &w, &h);
			SDL_SetWindowPosition(window->window,
				(1920 - w) / 2, 1080 - h - 80);
			return;
		}
		int w = kWindowWidth, h = kWindowHeight;
		SDL_GetWindowSize(window->window, &w, &h);
		int x = bounds.x + (bounds.w - w) / 2;
		int y = bounds.y + bounds.h - h - 80;
		if (y < bounds.y)
			y = bounds.y;
		SDL_SetWindowPosition(window->window, x, y);
	}

	void apply_saved_position()
	{
		if (!window || !window->window)
			return;
		int w = kWindowWidth, h = kWindowHeight;
		SDL_GetWindowSize(window->window, &w, &h);
		if (saved_x > -30000 && saved_y > -30000 &&
			point_on_display(saved_x + w / 2, saved_y + h / 2))
			SDL_SetWindowPosition(window->window, saved_x, saved_y);
		else
			apply_default_position();
		int x = 0, y = 0;
		SDL_GetWindowPosition(window->window, &x, &y);
		saved_x = x;
		saved_y = y;
	}

	void ensure_on_screen()
	{
		if (!window || !window->window)
			return;
		int x = 0, y = 0, w = kWindowWidth, h = kWindowHeight;
		SDL_GetWindowPosition(window->window, &x, &y);
		SDL_GetWindowSize(window->window, &w, &h);
		if (!point_on_display(x + w / 2, y + h / 2))
			apply_default_position();
	}

	void set_enabled(bool on)
	{
		enabled = on;
		if (!window || !window->window)
			return;
		if (on)
		{
			ensure_on_screen();
			SDL_ShowWindow(window->window);
			SDL_SetWindowAlwaysOnTop(window->window, true);
		}
		else
		{
			SDL_HideWindow(window->window);
		}
	}

	void reload_lines(const std::string& path)
	{
		track_path = path;
		lyrics = path.empty() ? music::library::Lyrics{}
			: music::library::load_lyrics(path);
		normalize_lines(lyrics, lines);
		active = 0;
		progress = 0.0f;
	}

	void update_content(const std::string& path, const std::string& title,
		double position_ms, double duration_ms, std::uint32_t accent_color)
	{
		if (path != track_path)
			reload_lines(path);
		track_title = title;
		accent = accent_color;

		if (lines.empty())
		{
			active = 0;
			progress = 0.0f;
			return;
		}

		const auto it = std::upper_bound(lines.begin(), lines.end(),
			position_ms, [](double value, const DisplayLine& line)
			{ return value < line.time_ms; });
		active = it == lines.begin() ? 0
			: static_cast<std::size_t>((it - lines.begin()) - 1);

		const DisplayLine& line = lines[active];
		double end_ms = active + 1 < lines.size()
			? lines[active + 1].time_ms : duration_ms;
		if (!(end_ms > line.time_ms))
			end_ms = line.time_ms + 6000.0;
		const double p = (position_ms - line.time_ms) /
			(end_ms - line.time_ms);
		progress = static_cast<float>(std::clamp(p, 0.0, 1.0));
	}

	void update(float delta)
	{
		if (!enabled || !window || !window->window || !ui || !canvas)
			return;

		int w = 0, h = 0;
		if (!SDL_GetWindowSizeInPixels(window->window, &w, &h) ||
			w <= 0 || h <= 0)
			return;
		window->sync_ui_scale();
		ui_scale = vgui_context_get_ui_scale(ui);
		if (ui_scale <= 0.0f)
			ui_scale = 1.0f;

		if (w != last_width || h != last_height)
		{
			last_width = w;
			last_height = h;
			vgui_context_set_size(ui, w, h);
			canvas->width = w;
			canvas->height = h;
		}
		compute_button_rect(static_cast<float>(w), ui_scale);
		vgui_update(ui, delta);
	}

	void draw(vgui_widget* widget, ovg_ctx_cb* cb, rvg_t* vg,
		float abs_x, float abs_y, float abs_w, float abs_h)
	{
		if (!cb || !vg || abs_w <= 1.0f || abs_h <= 1.0f)
			return;

		const float scale = ui_scale > 0.0f ? ui_scale : 1.0f;
		compute_button_rect(abs_w, scale);

		// 当前行。没有歌词时退回显示曲名 + 提示，避免浮层变成一块空白。
		std::string current;
		std::string next;
		float p = progress;
		if (lines.empty())
		{
			current = track_title.empty() ? "桌面歌词" : track_title;
			next = track_path.empty() ? "播放歌曲后显示歌词" : "未找到同名 .lrc 歌词";
			p = 0.0f;
		}
		else
		{
			current = lines[active].text;
			if (active + 1 < lines.size())
				next = lines[active + 1].text;
		}

		const float margin = 42.0f * scale;
		const float cur_top = abs_y + abs_h * 0.16f;
		const float cur_h = abs_h * 0.38f;
		const float next_top = abs_y + abs_h * 0.57f;
		const float next_h = abs_h * 0.19f;
		const float hint_top = abs_y + abs_h * 0.80f;
		const float hint_h = abs_h * 0.14f;

		float cur_font = fit_font(widget, current, 34.0f, 18.0f,
			abs_w - margin * 2.0f);
		float cur_w = vgui_widget_measure_text_sized(widget,
			current.c_str(), cur_font);
		const float cur_x = abs_x + (abs_w - cur_w) * 0.5f;
		draw_text_shadow(widget, cb, vg, current, cur_x, cur_top, cur_w,
			cur_h, lines.empty() ? kBaseTextDim : kBaseText, 0.0f,
			cur_font, scale);

		// 卡拉 OK 填充：基础色之上再画一遍强调色，裁剪宽度 = 文本宽度 × 进度。
		if (!lines.empty() && p > 0.001f)
		{
			const Rgb rgb = unpack_rgb(accent);
			const std::uint32_t fill = 0xFF000000u |
				(static_cast<std::uint32_t>(rgb.r * 255.0f) << 16) |
				(static_cast<std::uint32_t>(rgb.g * 255.0f) << 8) |
				static_cast<std::uint32_t>(rgb.b * 255.0f);
			draw_text(widget, cb, vg, current, cur_x, cur_top,
				cur_w * p, cur_h, fill, 0.0f, cur_font);
		}

		if (!next.empty())
		{
			float next_font = fit_font(widget, next, 17.0f, 11.0f,
				abs_w - margin * 2.0f);
			float next_w = vgui_widget_measure_text_sized(widget,
				next.c_str(), next_font);
			const float next_x = abs_x + (abs_w - next_w) * 0.5f;
			draw_text_shadow(widget, cb, vg, next, next_x, next_top, next_w,
				next_h, kNextText, 0.0f, next_font, scale);
		}

		// 解锁状态：画一圈强调色边框和操作提示，让用户知道当前整窗可拖。
		if (!locked)
		{
			const Rgb rgb = unpack_rgb(accent);
			cb->new_path(vg);
			cb->rounded_rectangle(vg, abs_x + 1.0f * scale,
				abs_y + 1.0f * scale, abs_w - 2.0f * scale,
				abs_h - 2.0f * scale, 10.0f * scale);
			cb->set_line_width(vg, 1.5f * scale);
			cb->set_source_rgba(vg, rgb.r, rgb.g, rgb.b, 0.55f);
			cb->stroke(vg);

			const std::string hint = "拖动歌词移动位置 · 点击右上角锁图标锁定";
			float hint_font = 12.0f;
			float hint_w = vgui_widget_measure_text_sized(widget,
				hint.c_str(), hint_font);
			const float hint_x = abs_x + (abs_w - hint_w) * 0.5f;
			draw_text_shadow(widget, cb, vg, hint, hint_x, hint_top, hint_w,
				hint_h, kHintText, 0.0f, hint_font, scale);
		}

		// 右上角锁按钮。锁定态压低透明度，不抢歌词；解锁态用强调色高亮。
		const float bx = abs_x + button_x;
		const float by = abs_y + button_y;
		const float bw = button_w;
		const float bh = button_h;
		const Rgb rgb = unpack_rgb(accent);
		cb->new_path(vg);
		cb->rounded_rectangle(vg, bx, by, bw, bh, bh * 0.5f);
		if (locked)
			cb->set_source_rgba(vg, 0.04f, 0.05f, 0.08f, 0.38f);
		else
			cb->set_source_rgba(vg, rgb.r, rgb.g, rgb.b, 0.88f);
		cb->fill(vg);

		cb->new_path(vg);
		cb->rounded_rectangle(vg, bx, by, bw, bh, bh * 0.5f);
		cb->set_line_width(vg, 1.0f * scale);
		cb->set_source_rgba(vg, 1.0f, 1.0f, 1.0f, locked ? 0.16f : 0.36f);
		cb->stroke(vg);

		draw_lock_icon(cb, vg, bx + bw * 0.5f, by + bh * 0.5f,
			bh * 0.84f, locked, locked ? 0.82f : 1.0f);
	}

	static void on_draw(vgui_widget* widget, ovg_ctx_cb* cb, rvg_t* vg,
		float abs_x, float abs_y, float abs_w, float abs_h,
		float delta_time, void* user)
	{
		(void)delta_time;
		if (user)
			static_cast<Impl*>(user)->draw(widget, cb, vg,
				abs_x, abs_y, abs_w, abs_h);
	}

	int on_event(vgui_widget* widget, const vgui_event* event)
	{
		if (!event || event->type != VGUI_EVENT_CLICK ||
			event->button != 1)
			return 0;
		float w = 0.0f, h = 0.0f;
		vgui_widget_get_rect(widget, nullptr, nullptr, &w, &h);
		const float scale = ui_scale > 0.0f ? ui_scale : 1.0f;
		compute_button_rect(w, scale);
		if (event->x >= button_x && event->x <= button_x + button_w &&
			event->y >= button_y && event->y <= button_y + button_h)
		{
			locked = !locked;
			return 1;
		}
		return 0;
	}

	static int on_event(vgui_widget* widget, const vgui_event* event,
		void* user)
	{
		return user ? static_cast<Impl*>(user)->on_event(widget, event) : 0;
	}

	void append_draw_data(draw_datas_cx& out)
	{
		if (!enabled || !window || !ui || !canvas || !commands)
			return;
		commands->clear(canvas);
		commands->reset_clip(canvas, 1);
		vgui_draw(ui, commands, canvas);
		out.set(&window->fbo);
		out.add(canvas);
	}
};

#ifdef _WIN32
std::unordered_map<HWND, DesktopLyrics::Impl*> DesktopLyrics::Impl::wnd_map;
#endif

DesktopLyrics::DesktopLyrics() : impl_(std::make_unique<Impl>()) {}

DesktopLyrics::~DesktopLyrics() = default;

bool DesktopLyrics::create(app_mgr* app, font_familys_t* fonts,
	ovg_ctx_cb* commands)
{
	if (!impl_)
		return false;
	impl_->app = app;
	impl_->fonts = fonts;
	impl_->commands = commands;
	if (!impl_->create())
	{
		impl_->destroy();
		return false;
	}
	return true;
}

void DesktopLyrics::destroy()
{
	if (impl_)
		impl_->destroy();
}

bool DesktopLyrics::valid() const
{
	return impl_ && impl_->window && impl_->ui && impl_->canvas;
}

bool DesktopLyrics::enabled() const
{
	return impl_ && impl_->enabled;
}

bool DesktopLyrics::locked() const
{
	return impl_ && impl_->locked;
}

void DesktopLyrics::set_enabled(bool on)
{
	if (impl_)
		impl_->set_enabled(on);
}

void DesktopLyrics::set_locked(bool locked)
{
	if (impl_)
		impl_->locked = locked;
}

void DesktopLyrics::restore_position(int x, int y)
{
	if (!impl_)
		return;
	impl_->saved_x = x;
	impl_->saved_y = y;
	impl_->apply_saved_position();
}

void DesktopLyrics::position(int* x, int* y) const
{
	if (!impl_)
	{
		if (x) *x = -32000;
		if (y) *y = -32000;
		return;
	}
	if (impl_->window && impl_->window->window)
	{
		SDL_GetWindowPosition(impl_->window->window, x, y);
		return;
	}
	if (x) *x = impl_->saved_x;
	if (y) *y = impl_->saved_y;
}

void DesktopLyrics::update(float delta, const std::string& track_path,
	const std::string& track_title, double position_ms,
	double duration_ms, std::uint32_t accent_color)
{
	if (!impl_)
		return;
	impl_->update_content(track_path, track_title, position_ms,
		duration_ms, accent_color);
	impl_->update(delta);
}

void DesktopLyrics::append_draw_data(draw_datas_cx& out)
{
	if (impl_)
		impl_->append_draw_data(out);
}

} // namespace music::ui
