// DesktopLyrics.cpp: 桌面歌词浮层的窗口、命中测试与自绘实现。
//
// 渲染路线：歌词先在离屏 FBO 里用 vgui/ovg 渲染，再把像素回读到 CPU，最后
// 通过 WS_EX_LAYERED + UpdateLayeredWindow 贴到桌面上。SDL3 GPU API 明确
// 拒绝 SDL_WINDOW_TRANSPARENT（见 SDL_ClaimWindowForGPUDevice），所以不能用
// 普通交换链窗口直接做逐像素透明。
//
// 透明与穿透：
//   - 窗口是分层窗口，位图使用预乘 alpha，完全透明处自然不遮挡桌面。
//   - 子类化 HWND 处理 WM_NCHITTEST：锁定时文字区域返回 HTTRANSPARENT，
//     只有右上角锁按钮返回 HTCLIENT；解锁后文字区域返回 HTCAPTION，
//     由系统原生拖动窗口。
//
// 同步：离屏 FBO 与主窗口在同一次 vgpu_render_frame() 里提交；下一帧开头
// 再用独立命令缓冲把上一帧的纹理下载回来并提交给分层窗口，避免在渲染
// 提交后立刻等待 GPU。
#include "DesktopLyrics.h"
#include "LyricHighlight.h"
#include "i18n/I18n.h"

#include "library/Lyrics.h"

#include <SDL3/SDL.h>
#include <SDL3/SDL_gpu.h>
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
#include <cctype>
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

// 桌面歌词的重绘上限。每次重绘都要录一遍带描边/阴影的矢量文字、渲染
// 离屏 FBO，再把整窗回读给分层窗口；20fps 足以让逐字填充保持连贯，
// 也把这条链路的 GPU 占用压到 60fps 主循环的三分之一。
constexpr Uint64 kMinRenderIntervalMs = 50;

// 进度至少让填充边缘移动这么多物理像素才值得重绘。按 fraction 判断时，
// 短句上 0.0015 的进度变化还不到一个像素，却会触发整窗渲染与回读。
constexpr float kMinFillDeltaPx = 1.5f;

// 填充边缘一次后退超过这个像素数视为拖动/seek 回跳：立即重绘，不等间隔。
constexpr float kSeekJumpPx = 12.0f;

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

// 保留 RGB，替换 alpha。用于按层级从同一歌词色派生基础色/下一行颜色。
std::uint32_t with_alpha(std::uint32_t color, float alpha)
{
	const float a = std::clamp(alpha, 0.0f, 1.0f);
	return (color & 0x00FFFFFFu) |
		(static_cast<std::uint32_t>(std::lround(a * 255.0f)) << 24);
}

// 按层级衰减已有 alpha，保留拾色器设定的透明度。
std::uint32_t scale_alpha(std::uint32_t color, float factor)
{
	const float a = static_cast<float>((color >> 24) & 0xFFu) / 255.0f;
	return with_alpha(color, a * std::clamp(factor, 0.0f, 1.0f));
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

// 回读纹理的字节序：分层窗口位图固定是 BGRA 预乘 alpha。
bool format_is_bgra(SDL_GPUTextureFormat format)
{
	return format == SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM ||
		format == SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM_SRGB;
}

bool format_is_rgba(SDL_GPUTextureFormat format)
{
	return format == SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM ||
		format == SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM_SRGB;
}

using library::LyricLine;
using library::LyricProgress;

// 同一时间戳的原文 / 译文合并成一行，桌面歌词一次只显示一行，避免翻译
// 行把当前行顶掉。空行（间奏）直接忽略，当前行会自然延续到下一句。
void normalize_lines(const music::library::Lyrics& lyrics,
	std::vector<LyricLine>& out)
{
	out.clear();
	out.reserve(lyrics.lines.size());
	for (const LyricLine& line : lyrics.lines)
	{
		if (blank_text(line.text))
			continue;
		if (!out.empty() && line.time_ms == out.back().time_ms)
		{
			auto& joined = out.back();
			if (joined.spans.empty() && !line.spans.empty())
			{
				// 原文放在译文前，否则横向裁切会把无逐字轨的前缀一同染色。
				auto translated = std::move(joined.text);
				joined = line;
				if (translated != line.text)
					joined.text += "  " + translated;
			}
			else if (line.text != joined.text)
				joined.text += "  " + line.text;
			continue;
		}
		out.push_back(line);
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

// vgui 的颜色是 0xAARRGGBB，ovg 的 text_style_t 使用 0xAABBGGRR。
std::uint32_t to_ovg_color(std::uint32_t color)
{
	return (color & 0xFF00FF00u) |
		((color & 0x00FF0000u) >> 16) |
		((color & 0x000000FFu) << 16);
}

// 文本样式绘制：vgui 的 custom draw 文本只做填充，但 ovg 的 text_style_t
// 原生支持矢量字形描边与阴影。这里直接调用 add_text，一次完成阴影、描边、
// 填充，阴影位置与颜色完全沿用 text_style_t 的参数。
void draw_text_styled(ovg_ctx_cb* cb, rvg_t* vg,
	font_familys_t* fonts, const std::string& text, float x, float y,
	float width, float height, std::uint32_t color,
	std::uint32_t stroke_color, float stroke_width,
	std::uint32_t shadow_color, float shadow_x, float shadow_y,
	float font_size, float scale)
{
	if (text.empty() || width <= 0.5f || height <= 0.5f || !fonts ||
		!cb || !vg)
		return;

	const float fs = font_size * scale;
	if (fs < 1.0f)
		return;
	const vg_font_metrics_t metrics = vg_get_font_metrics(fonts, fs);
	const float measured = vg_measure_text_width(fonts,
		static_cast<int>(fs), text.c_str(), static_cast<int>(text.size()));
	const float tw = std::max(width, measured);
	const float th = std::max(height, metrics.line_height);

	text_style_t st = {};
	st.family = fonts;
	st.fontsize = fs;
	st.color = to_ovg_color(color);
	// 正数：ovg 用矢量路径描边；0 表示关闭描边。
	st.stroke = stroke_width > 0.01f ? stroke_width * scale : 0.0f;
	st.color_stroke = to_ovg_color(stroke_color);
	st.shadow_pos = { shadow_x * scale, shadow_y * scale };
	st.color_shadow = to_ovg_color(shadow_color);
	st.min_subpixel = 1;

	text_box_rt box = {};
	box.text_align = { 0.0f, 0.5f };
	box.rc = { static_cast<int>(x), static_cast<int>(y),
		static_cast<int>(tw), static_cast<int>(th) };
	box.baseline = static_cast<int>(metrics.ascent);

	text_st_t t = {};
	t.pos = { x, y };
	t.size = { tw, height };
	t.text = text.c_str();
	t.text_len = static_cast<int>(text.size());
	cb->add_text(vg, &t, &st, &box);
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
	SDL_Window* window = nullptr;
	vgui_context* ui = nullptr;
	rvg_t* canvas = nullptr;
	vgui_widget* custom = nullptr;

	// 离屏目标与回读。fbo 属于主窗口共享的 vgpu 上下文，颜色格式与交换链
	// 一致（Windows 上通常是 BGRA8）。
	vgpu_ctx_t* gpu_ctx = nullptr;
	vg_fbo_t fbo = {};
	SDL_GPUTransferBuffer* readback = nullptr;
	int readback_bytes = 0;
	bool awaiting_present = false;
	bool needs_render = false;
	bool force_render = true;
	bool readback_error_logged = false;
	Uint64 last_render_ms = 0;

#ifdef _WIN32
	// 分层窗口位图（预乘 BGRA、自上而下）。
	HDC dib_dc = nullptr;
	HBITMAP dib = nullptr;
	HBITMAP dib_old = nullptr;
	void* dib_bits = nullptr;
	int dib_w = 0;
	int dib_h = 0;
#endif

	bool enabled = false;
	bool locked = true;
	int saved_x = -32000;
	int saved_y = -32000;

	int last_width = 0;
	int last_height = 0;
	float ui_scale = 1.0f;

	std::string track_path;
	std::string track_title;
	bool lyrics_ready = false;
	std::uint64_t lyrics_revision = 0;
	std::vector<LyricLine> lines;
	std::size_t active = 0;
	LyricProgress progress;
	std::uint32_t accent = 0xFF5B9CFF;
	DesktopLyricsStyle style;

	// 已经写进离屏纹理的视觉状态。用它们判断“这一帧真的需要重绘吗”，
	// 暂停时就能完全跳过渲染与回读。
	std::string drawn_title;
	bool drawn_lines_empty = true;
	std::size_t drawn_active = 0;
	LyricProgress drawn_progress;
	LyricHighlightSpan drawn_highlight;
	LyricHighlightSpan painted_highlight;
	bool drawn_locked = true;
	std::uint32_t drawn_accent = 0;

	// 自绘时缓存的锁按钮矩形（物理像素），WM_NCHITTEST 用它做命中测试。
	float button_x = 0.0f;
	float button_y = 0.0f;
	float button_w = 0.0f;
	float button_h = 0.0f;

#ifdef _WIN32
	HWND hwnd = nullptr;
	WNDPROC old_proc = nullptr;
	bool button_pressed = false;
	static std::unordered_map<HWND, Impl*> wnd_map;

	bool over_button(int client_x, int client_y) const
	{
		return client_x >= button_x && client_x <= button_x + button_w &&
			client_y >= button_y && client_y <= button_y + button_h;
	}

	void toggle_locked()
	{
		locked = !locked;
		force_render = true;
	}

	void apply_style(const DesktopLyricsStyle& next)
	{
		if (next.follow_theme == style.follow_theme &&
			next.text_color == style.text_color &&
			next.stroke_color == style.stroke_color &&
			next.stroke_width == style.stroke_width &&
			next.shadow_color == style.shadow_color &&
			next.shadow_x == style.shadow_x &&
			next.shadow_y == style.shadow_y &&
			next.base_color == style.base_color)
			return;
		style = next;
		// 颜色变化与进度无关，暂停时也要立即重绘。
		force_render = true;
	}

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
		// 解锁后文字区域是 HTCAPTION，系统默认会在双击时最大化无边框窗口。
		// 浮层尺寸固定，吞掉双击避免它被撑满整块屏幕。
		if (self && msg == WM_NCLBUTTONDBLCLK)
			return 0;

		// 锁按钮是唯一的客户端区域；按下/抬起都只在这个小矩形内处理。
		if (self && msg == WM_LBUTTONDOWN &&
			self->over_button(GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)))
		{
			self->button_pressed = true;
			SetCapture(hwnd);
			return 0;
		}
		if (self && msg == WM_LBUTTONUP && self->button_pressed)
		{
			self->button_pressed = false;
			ReleaseCapture();
			if (self->over_button(GET_X_LPARAM(lparam),
				GET_Y_LPARAM(lparam)))
				self->toggle_locked();
			return 0;
		}
		if (self && msg == WM_SETCURSOR &&
			LOWORD(lparam) == HTCLIENT)
		{
			// 只有锁按钮会返回 HTCLIENT，这里用小手提示可点击。
			SetCursor(LoadCursorA(nullptr, IDC_HAND));
			return TRUE;
		}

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

#ifdef _WIN32
	void release_dib()
	{
		if (dib_dc && dib_old)
			SelectObject(dib_dc, dib_old);
		if (dib)
			DeleteObject(dib);
		if (dib_dc)
			DeleteDC(dib_dc);
		dib_dc = nullptr;
		dib = nullptr;
		dib_old = nullptr;
		dib_bits = nullptr;
		dib_w = 0;
		dib_h = 0;
	}

	bool create_dib(int width, int height)
	{
		release_dib();
		if (width <= 0 || height <= 0)
			return false;
		BITMAPINFO bmi{};
		bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
		bmi.bmiHeader.biWidth = width;
		bmi.bmiHeader.biHeight = -height;   // 自上而下，和 vgui 坐标一致
		bmi.bmiHeader.biPlanes = 1;
		bmi.bmiHeader.biBitCount = 32;
		bmi.bmiHeader.biCompression = BI_RGB;
		HDC screen = GetDC(nullptr);
		if (!screen)
			return false;
		dib_dc = CreateCompatibleDC(screen);
		dib = CreateDIBSection(screen, &bmi, DIB_RGB_COLORS,
			&dib_bits, nullptr, 0);
		ReleaseDC(nullptr, screen);
		if (!dib_dc || !dib || !dib_bits)
		{
			release_dib();
			return false;
		}
		dib_old = static_cast<HBITMAP>(SelectObject(dib_dc, dib));
		dib_w = width;
		dib_h = height;
		return true;
	}

	void present_layered()
	{
		if (!hwnd || !dib_dc || !dib_bits)
			return;
		HDC screen = GetDC(nullptr);
		if (!screen)
			return;
		POINT src{ 0, 0 };
		SIZE size{ dib_w, dib_h };
		BLENDFUNCTION blend{};
		blend.BlendOp = AC_SRC_OVER;
		blend.SourceConstantAlpha = 255;
		blend.AlphaFormat = AC_SRC_ALPHA;
		UpdateLayeredWindow(hwnd, screen, nullptr, &size, dib_dc, &src,
			0, &blend, ULW_ALPHA);
		ReleaseDC(nullptr, screen);
	}
#endif

	void destroy()
	{
		awaiting_present = false;
		needs_render = false;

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
		release_dib();
#endif
		if (ui)
		{
			vgui_destroy(ui);
			ui = nullptr;
		}
		if (commands && canvas)
		{
			commands->destroy_rvg(canvas);
			canvas = nullptr;
		}
		if (app && app->device)
			SDL_WaitForGPUIdle(app->device);
		vgpu_destroy_fbo(&fbo);
		gpu_ctx = nullptr;
		if (app && app->device && readback)
		{
			SDL_ReleaseGPUTransferBuffer(app->device, readback);
			readback = nullptr;
			readback_bytes = 0;
		}
		if (window)
		{
			SDL_DestroyWindow(window);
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

	bool rebuild_target(int width, int height)
	{
		if (!gpu_ctx || width <= 0 || height <= 0)
			return false;
		if (app && app->device)
			SDL_WaitForGPUIdle(app->device);
		vgpu_destroy_fbo(&fbo);
		// 浮层只有文字与圆角图形。沿用主上下文的 8x MSAA 会让这个每帧
		// 重绘的离屏目标多出一倍的填充与解析带宽；4x 已能覆盖矢量描边
		// 的边缘，必要时回退到上下文默认值。
		int samples = 0;
		if (app && app->device && SDL_GPUTextureSupportsSampleCount(app->device,
			vgpu_color_format(gpu_ctx), SDL_GPU_SAMPLECOUNT_4))
			samples = 4;
		fbo = vgpu_create_fbo(gpu_ctx, width, height, nullptr, 0,
			SDL_GPU_TEXTUREFORMAT_INVALID, samples);
		// 同一张纹理每帧重写时，cycle 让 SDL 轮换内部资源，避免和上一帧
		// 尚未完成的绘制产生写-写依赖。
		fbo.cycle_target = true;
		awaiting_present = false;
		if (!fbo.color_tex)
		{
			std::fprintf(stderr, "[desktop-lyrics] create fbo failed: %s\n",
				SDL_GetError());
			return false;
		}
		return true;
	}

	bool ensure_readback_buffer(int width, int height)
	{
		if (!app || !app->device)
			return false;
		const int need = width * height * 4;
		if (readback && readback_bytes >= need)
			return true;
		if (readback)
			SDL_ReleaseGPUTransferBuffer(app->device, readback);
		readback = nullptr;
		readback_bytes = 0;
		SDL_GPUTransferBufferCreateInfo info{};
		info.usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD;
		info.size = static_cast<Uint32>(need);
		readback = SDL_CreateGPUTransferBuffer(app->device, &info);
		if (!readback)
		{
			std::fprintf(stderr,
				"[desktop-lyrics] create readback buffer failed: %s\n",
				SDL_GetError());
			return false;
		}
		readback_bytes = need;
		return true;
	}

	// 把离屏纹理的上一帧内容下载到分层窗口位图。调用点在本帧渲染之前，
	// 所以下载的确定是“已经画完、还没被新帧覆盖”的内容。
	void present_pending()
	{
		if (!enabled || !awaiting_present)
			return;
		awaiting_present = false;
		if (!window || !app || !app->device)
			return;
		if (gpu_ctx != app->vgctx)
		{
			// 主上下文被 MSAA 切换等操作替换：下一帧重建目标。
			force_render = true;
			return;
		}
#ifdef _WIN32
		if (!hwnd || !dib_dc || !dib_bits)
		{
			force_render = true;
			return;
		}
#endif
		const int w = last_width;
		const int h = last_height;
		if (w <= 0 || h <= 0 || !ensure_readback_buffer(w, h))
		{
			force_render = true;
			return;
		}
		SDL_GPUTexture* texture = vgpu_fbo_color_texture(&fbo);
		if (!texture)
		{
			force_render = true;
			return;
		}

		const SDL_GPUTextureFormat format = vgpu_color_format(gpu_ctx);
		const bool bgra = format_is_bgra(format);
		const bool rgba = format_is_rgba(format);
		if (!bgra && !rgba)
		{
			if (!readback_error_logged)
			{
				readback_error_logged = true;
				std::fprintf(stderr,
					"[desktop-lyrics] unsupported color format %d\n",
					static_cast<int>(format));
			}
			force_render = true;
			return;
		}

		SDL_GPUCommandBuffer* cmd = SDL_AcquireGPUCommandBuffer(app->device);
		if (!cmd)
		{
			force_render = true;
			return;
		}
		SDL_GPUCopyPass* pass = SDL_BeginGPUCopyPass(cmd);
		if (!pass)
		{
			SDL_CancelGPUCommandBuffer(cmd);
			force_render = true;
			return;
		}
		SDL_GPUTextureRegion source{};
		source.texture = texture;
		source.w = static_cast<Uint32>(w);
		source.h = static_cast<Uint32>(h);
		source.d = 1;
		SDL_GPUTextureTransferInfo destination{};
		destination.transfer_buffer = readback;
		SDL_DownloadFromGPUTexture(pass, &source, &destination);
		SDL_EndGPUCopyPass(pass);

		SDL_GPUFence* fence = SDL_SubmitGPUCommandBufferAndAcquireFence(cmd);
		if (!fence)
		{
			force_render = true;
			return;
		}
		SDL_WaitForGPUFences(app->device, true, &fence, 1);
		SDL_ReleaseGPUFence(app->device, fence);

		void* mapped = SDL_MapGPUTransferBuffer(app->device, readback, false);
		if (!mapped)
		{
			force_render = true;
			return;
		}

#ifdef _WIN32
		const std::size_t pixels =
			static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
		if (dib_w == w && dib_h == h && dib_bits)
		{
			std::uint8_t* dst = static_cast<std::uint8_t*>(dib_bits);
			const std::uint8_t* src = static_cast<const std::uint8_t*>(mapped);
			if (bgra)
			{
				std::memcpy(dst, src, pixels * 4);
			}
			else
			{
				for (std::size_t i = 0; i < pixels; ++i)
				{
					dst[i * 4 + 0] = src[i * 4 + 2];
					dst[i * 4 + 1] = src[i * 4 + 1];
					dst[i * 4 + 2] = src[i * 4 + 0];
					dst[i * 4 + 3] = src[i * 4 + 3];
				}
			}
			present_layered();
		}
#else
		(void)bgra;
		(void)rgba;
#endif
		SDL_UnmapGPUTransferBuffer(app->device, readback);
	}

	void ensure_target_size()
	{
		if (!window || !ui || !app || !app->vgctx)
			return;
		int w = 0, h = 0;
		if (!SDL_GetWindowSizeInPixels(window, &w, &h) || w <= 0 || h <= 0)
			return;

		// 文本图元用 rvg_t::width/height 构建正交投影（见 ovg 的
		// submit_draw_list）；不更新会让文字被变换到屏幕外。
		if (canvas)
		{
			canvas->width = w;
			canvas->height = h;
		}

		float scale = SDL_GetWindowDisplayScale(window);
		if (!std::isfinite(scale) || scale <= 0.0f)
			scale = 1.0f;
		if (std::fabs(scale - ui_scale) > 1e-4f)
		{
			ui_scale = scale;
			vgui_context_set_ui_scale(ui, scale);
			force_render = true;
		}

		if (gpu_ctx != app->vgctx)
		{
			gpu_ctx = app->vgctx;
			if (!rebuild_target(w, h))
				return;
			vgui_context_set_size(ui, w, h);
			last_width = w;
			last_height = h;
#ifdef _WIN32
			create_dib(w, h);
#endif
			force_render = true;
			return;
		}

		if (w != last_width || h != last_height)
		{
			if (!rebuild_target(w, h))
				return;
			vgui_context_set_size(ui, w, h);
			last_width = w;
			last_height = h;
#ifdef _WIN32
			create_dib(w, h);
#endif
			force_render = true;
		}
	}

	bool create()
	{
		if (!app || !app->device || !app->vgctx || !fonts || !commands)
			return false;

		// 分层窗口自己管理像素，不参与 SDL GPU 的窗口/交换链。
		SDL_SetHint(SDL_HINT_WINDOW_ACTIVATE_WHEN_SHOWN, "0");
		SDL_SetHint("SDL_BORDERLESS_WINDOWED_STYLE", "0");
		window = SDL_CreateWindow(music::i18n::tg("桌面歌词"), kWindowWidth, kWindowHeight,
			SDL_WINDOW_BORDERLESS | SDL_WINDOW_UTILITY |
			SDL_WINDOW_NOT_FOCUSABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY |
			SDL_WINDOW_HIDDEN);
		SDL_ResetHint("SDL_BORDERLESS_WINDOWED_STYLE");
		SDL_ResetHint(SDL_HINT_WINDOW_ACTIVATE_WHEN_SHOWN);
		if (!window)
		{
			std::fprintf(stderr, "[desktop-lyrics] create window failed: %s\n",
				SDL_GetError());
			return false;
		}

		SDL_SetWindowAlwaysOnTop(window, true);
		SDL_SetWindowResizable(window, false);

#ifdef _WIN32
		hwnd = static_cast<HWND>(SDL_GetPointerProperty(
			SDL_GetWindowProperties(window),
			SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));
		if (!hwnd)
		{
			std::fprintf(stderr, "[desktop-lyrics] no HWND\n");
			destroy();
			return false;
		}
		const LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
		SetWindowLongPtrW(hwnd, GWL_EXSTYLE,
			ex | WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE);
		SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0,
			SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
		wnd_map[hwnd] = this;
		old_proc = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(hwnd,
			GWLP_WNDPROC,
			reinterpret_cast<LONG_PTR>(&Impl::overlay_wnd_proc)));
#else
		// 非 Windows 平台暂时没有分层窗口实现。
		std::fprintf(stderr, "[desktop-lyrics] unsupported platform\n");
		destroy();
		return false;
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
		vgui_custom_set_clip_content(custom, 1);
		vgui_widget_set_cursor(custom, VGUI_CURSOR_HAND);

		int px_w = kWindowWidth, px_h = kWindowHeight;
		SDL_GetWindowSizeInPixels(window, &px_w, &px_h);
		if (px_w <= 0 || px_h <= 0)
		{
			px_w = kWindowWidth;
			px_h = kWindowHeight;
		}
		float scale = SDL_GetWindowDisplayScale(window);
		if (!std::isfinite(scale) || scale <= 0.0f)
			scale = 1.0f;
		ui_scale = scale;
		vgui_context_set_ui_scale(ui, scale);
		vgui_context_set_size(ui, px_w, px_h);
		if (canvas)
		{
			canvas->width = px_w;
			canvas->height = px_h;
		}

		gpu_ctx = app->vgctx;
		if (!rebuild_target(px_w, px_h))
		{
			destroy();
			return false;
		}
		last_width = px_w;
		last_height = px_h;

		const SDL_GPUTextureFormat format = vgpu_color_format(gpu_ctx);
		if (!format_is_bgra(format) && !format_is_rgba(format))
		{
			std::fprintf(stderr,
				"[desktop-lyrics] unsupported color format %d\n",
				static_cast<int>(format));
			destroy();
			return false;
		}

#ifdef _WIN32
		if (!create_dib(px_w, px_h))
		{
			std::fprintf(stderr, "[desktop-lyrics] create DIB failed\n");
			destroy();
			return false;
		}
#endif

		SDL_HideWindow(window);
		return true;
	}

	void apply_default_position()
	{
		if (!window)
			return;
		SDL_Rect bounds{};
		if (!SDL_GetDisplayUsableBounds(SDL_GetPrimaryDisplay(), &bounds))
		{
			int w = kWindowWidth, h = kWindowHeight;
			SDL_GetWindowSize(window, &w, &h);
			SDL_SetWindowPosition(window,
				(1920 - w) / 2, 1080 - h - 80);
			return;
		}
		int w = kWindowWidth, h = kWindowHeight;
		SDL_GetWindowSize(window, &w, &h);
		int x = bounds.x + (bounds.w - w) / 2;
		int y = bounds.y + bounds.h - h - 80;
		if (y < bounds.y)
			y = bounds.y;
		SDL_SetWindowPosition(window, x, y);
	}

	void apply_saved_position()
	{
		if (!window)
			return;
		int w = kWindowWidth, h = kWindowHeight;
		SDL_GetWindowSize(window, &w, &h);
		if (saved_x > -30000 && saved_y > -30000 &&
			point_on_display(saved_x + w / 2, saved_y + h / 2))
			SDL_SetWindowPosition(window, saved_x, saved_y);
		else
			apply_default_position();
		int x = 0, y = 0;
		SDL_GetWindowPosition(window, &x, &y);
		saved_x = x;
		saved_y = y;
	}

	void ensure_on_screen()
	{
		if (!window)
			return;
		int x = 0, y = 0, w = kWindowWidth, h = kWindowHeight;
		SDL_GetWindowPosition(window, &x, &y);
		SDL_GetWindowSize(window, &w, &h);
		if (!point_on_display(x + w / 2, y + h / 2))
			apply_default_position();
	}

	void set_enabled(bool on)
	{
		enabled = on;
		if (!window)
			return;
		if (on)
		{
			ensure_on_screen();
			SDL_ShowWindow(window);
			SDL_SetWindowAlwaysOnTop(window, true);
			force_render = true;
			last_render_ms = 0;
		}
		else
		{
			awaiting_present = false;
			needs_render = false;
			SDL_HideWindow(window);
		}
	}

	void reload_lines(const std::string& path, const music::library::Lyrics* lyrics)
	{
		track_path = path;
		lyrics_ready = lyrics != nullptr;
		if (lyrics)
			normalize_lines(*lyrics, lines);
		else
			lines.clear();
		active = 0;
		progress = {};
		force_render = true;
	}

	void update_content(const std::string& path, const music::library::Lyrics* lyrics,
		std::uint64_t revision, const std::string& title,
		double position_ms, double duration_ms, std::uint32_t accent_color)
	{
		if (lyrics_revision != revision)
		{
			lyrics_revision = revision;
			reload_lines(path, lyrics);
		}
		track_title = title;
		accent = accent_color;

		if (lines.empty())
		{
			active = 0;
			progress = {};
			return;
		}

		const auto it = std::upper_bound(lines.begin(), lines.end(),
			position_ms, [](double value, const LyricLine& line)
			{ return value < line.time_ms; });
		active = it == lines.begin() ? 0
			: static_cast<std::size_t>((it - lines.begin()) - 1);

		const LyricLine& line = lines[active];
		const double end_ms = active + 1 < lines.size()
			? lines[active + 1].time_ms : duration_ms;
		progress = line.progress_at(position_ms, end_ms);
	}

	void update(float delta)
	{
		if (!enabled || !window || !ui || !canvas)
			return;

		ensure_target_size();
		if (!gpu_ctx || !app || gpu_ctx != app->vgctx || !fbo.color_tex)
			return;

		const bool empty = lines.empty();
		const bool structural = force_render ||
			empty != drawn_lines_empty ||
			track_title != drawn_title ||
			active != drawn_active ||
			locked != drawn_locked ||
			accent != drawn_accent;
		// 逐字时间轴的词边界变化是离散跳变，必须立即重绘；词内进度则按
		// 上次绘制的填充像素区间推算新宽度，边缘移动不足 1.5 像素时跳过。
		const bool span_changed =
			progress.begin_byte != drawn_progress.begin_byte ||
			progress.end_byte != drawn_progress.end_byte;
		const float fraction = std::clamp(progress.fraction, 0.0f, 1.0f);
		const float estimated = drawn_highlight.start +
			(drawn_highlight.end - drawn_highlight.start) * fraction;
		const float delta_px = estimated - drawn_highlight.width;
		const bool visible_move = std::fabs(delta_px) >= kMinFillDeltaPx;
		// 大幅后退通常是 seek，立即跟上；小回跳（位置量化抖动）按间隔节流。
		const bool back_jump = delta_px <= -kSeekJumpPx;
		const Uint64 now = SDL_GetTicks();
		const bool interval_elapsed =
			now - last_render_ms >= kMinRenderIntervalMs;

		// 切行、词边界、锁状态、曲名等变化立即重绘；词内进度最多 20fps，
		// 且填充没有可见移动时（暂停、间奏、停顿）完全不渲染、不回读。
		if (structural || span_changed || back_jump ||
			(visible_move && interval_elapsed))
		{
			vgui_update(ui, delta);
			needs_render = true;
			force_render = false;
		}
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
		if (lines.empty())
		{
			current = track_title.empty() ? music::i18n::tg("桌面歌词") : track_title;
			next = track_path.empty() ? music::i18n::tg("播放歌曲后显示歌词")
				: lyrics_ready ? music::i18n::tg("没有带时间轴的歌词")
				               : music::i18n::tg("正在读取歌词…");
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

		float next_font = 0.0f;
		float next_w = 0.0f;
		float next_x = 0.0f;
		if (!next.empty())
		{
			next_font = fit_font(widget, next, 17.0f, 11.0f,
				abs_w - margin * 2.0f);
			next_w = vgui_widget_measure_text_sized(widget,
				next.c_str(), next_font);
			next_x = abs_x + (abs_w - next_w) * 0.5f;
		}

		// 配色：文本底色用于尚未播放的部分；播放进度经过后改用主题强调色
		// （跟随主题）或独立歌词色。下一行从同一底色降低透明度派生。
		const bool follow = style.follow_theme;
		const float base_alpha =
			static_cast<float>((style.base_color >> 24) & 0xFFu) / 255.0f;
		const std::uint32_t cur_base = with_alpha(style.base_color,
			base_alpha * (lines.empty() ? 0.78f : 1.0f));
		const std::uint32_t next_base =
			with_alpha(style.base_color, base_alpha * 0.60f);
		const std::uint32_t fill = follow
			? (0xFF000000u | (accent & 0x00FFFFFFu))
			: with_alpha(style.text_color, 1.0f);

		// 解锁状态：先铺一层很淡的底色，再画边框和提示。
		// 分层窗口只在 alpha>0 的像素上接收鼠标消息，纯透明区域会直接
		// 穿透给下层窗口；没有这层底色时只有字形本身能拖，看起来就像
		// 「解锁后拖不动」。alpha 保持很低，仍能看清桌面。
		if (!locked)
		{
			const Rgb rgb = unpack_rgb(accent);
			cb->new_path(vg);
			cb->rounded_rectangle(vg, abs_x, abs_y, abs_w, abs_h,
				10.0f * scale);
			cb->set_source_rgba(vg, 0.02f, 0.03f, 0.06f, 0.12f);
			cb->fill(vg);

			cb->new_path(vg);
			cb->rounded_rectangle(vg, abs_x + 1.0f * scale,
				abs_y + 1.0f * scale, abs_w - 2.0f * scale,
				abs_h - 2.0f * scale, 10.0f * scale);
			cb->set_line_width(vg, 1.5f * scale);
			cb->set_source_rgba(vg, rgb.r, rgb.g, rgb.b, 0.55f);
			cb->stroke(vg);
		}

		// 阴影、描边、正文由 ovg 的 text_style_t 一次绘制；阴影参数
		// 直接对应 color_shadow / shadow_pos。下一行用更细、更淡的
		// 描边与阴影，保持主次层级。
		draw_text_styled(cb, vg, fonts, current, cur_x, cur_top,
			cur_w, cur_h, cur_base, style.stroke_color, style.stroke_width,
			style.shadow_color, style.shadow_x, style.shadow_y, cur_font,
			scale);

		// 卡拉 OK 填充：未播放部分保持文本底色，进度经过的宽度再画一遍
		// 歌词色。逐字时间轴只映射到正在演唱的文字边界，不按整行平均推进。
		// 即使当前填充为 0 也记下区间：下一帧要靠它把 fraction 换算成像素，
		// 否则行首字（fraction 从 0 开始）会被误判成没有变化。
		painted_highlight = {};
		if (!lines.empty())
		{
			painted_highlight = lyric_highlight_span(widget, current, cur_font,
				cur_w, progress);
			const float filled = painted_highlight.width;
			if ((progress.begin_byte || progress.fraction > 0.0f) && filled > 0.5f)
			{
				if (lines[active].rtl && progress.end_byte &&
					cb->get_clip_rect && cb->clip_rect && cb->set_clip_rect)
				{
					int clip[4] = {};
					cb->get_clip_rect(vg, clip);
					const int left = static_cast<int>(std::floor(cur_x + cur_w - filled));
					const int right = static_cast<int>(std::ceil(cur_x + cur_w));
					const int x0 = std::max(left, clip[0]);
					const int x1 = std::min(right, clip[0] + clip[2]);
					if (x1 > x0 && clip[3] > 0)
					{
						cb->clip_rect(vg, x0, clip[1], x1 - x0, clip[3]);
						draw_text(widget, cb, vg, current, cur_x, cur_top, cur_w, cur_h, fill, 0.0f, cur_font);
						cb->set_clip_rect(vg, clip);
					}
				}
				else
					draw_text(widget, cb, vg, current, cur_x, cur_top, filled, cur_h, fill, 0.0f, cur_font);
			}
		}

		if (!next.empty())
			draw_text_styled(cb, vg, fonts, next, next_x, next_top,
				next_w, next_h, next_base,
				scale_alpha(style.stroke_color, 0.65f),
				style.stroke_width * 0.75f,
				scale_alpha(style.shadow_color, 0.65f), style.shadow_x,
				style.shadow_y, next_font, scale);

		if (!locked)
		{
			const std::string hint = music::i18n::tg(
				"拖动歌词移动位置 · 点击右上角锁图标锁定");
			const float hint_font = 12.0f;
			const float hint_w = vgui_widget_measure_text_sized(widget,
				hint.c_str(), hint_font);
			const float hint_x = abs_x + (abs_w - hint_w) * 0.5f;
			draw_text_shadow(widget, cb, vg, hint, hint_x, hint_top, hint_w,
				hint_h, kHintText, 0.0f, hint_font, scale);
		}

		// 右上角锁按钮。两种状态都用中性半透明底：强调色圆底会盖住
		// 右上角边框，看起来像一块蓝色补丁。解锁态已有整窗淡底和边框，
		// 靠变形的开锁图标本身就足够提示。
		const float bx = abs_x + button_x;
		const float by = abs_y + button_y;
		const float bw = button_w;
		const float bh = button_h;
		cb->new_path(vg);
		cb->rounded_rectangle(vg, bx, by, bw, bh, bh * 0.5f);
		cb->set_source_rgba(vg, 0.04f, 0.05f, 0.08f, 0.38f);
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

	void append_draw_data(draw_datas_cx& out)
	{
		if (!enabled || !needs_render || awaiting_present ||
			!window || !ui || !canvas || !commands || !fbo.color_tex)
			return;
		commands->clear(canvas);
		commands->reset_clip(canvas, 1);
		vgui_draw(ui, commands, canvas);
		out.set(&fbo);
		out.add(canvas);

		needs_render = false;
		awaiting_present = true;
		last_render_ms = SDL_GetTicks();
		drawn_title = track_title;
		drawn_lines_empty = lines.empty();
		drawn_active = active;
		drawn_progress = progress;
		drawn_highlight = painted_highlight;
		drawn_locked = locked;
		drawn_accent = accent;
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
	return impl_ && impl_->window && impl_->ui && impl_->canvas &&
		impl_->fbo.color_tex;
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
	if (impl_ && impl_->locked != locked)
	{
		impl_->locked = locked;
		impl_->force_render = true;
	}
}

void DesktopLyrics::set_style(const DesktopLyricsStyle& style)
{
	if (impl_)
		impl_->apply_style(style);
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
	if (impl_->window)
	{
		SDL_GetWindowPosition(impl_->window, x, y);
		return;
	}
	if (x) *x = impl_->saved_x;
	if (y) *y = impl_->saved_y;
}

void DesktopLyrics::update(float delta, const std::string& track_path,
	const music::library::Lyrics* lyrics, std::uint64_t lyrics_revision,
	const std::string& track_title, double position_ms,
	double duration_ms, std::uint32_t accent_color)
{
	if (!impl_)
		return;
	impl_->update_content(track_path, lyrics, lyrics_revision, track_title, position_ms,
		duration_ms, accent_color);
	impl_->update(delta);
}

void DesktopLyrics::present_pending()
{
	if (impl_)
		impl_->present_pending();
}

void DesktopLyrics::append_draw_data(draw_datas_cx& out)
{
	if (impl_)
		impl_->append_draw_data(out);
}

} // namespace music::ui
