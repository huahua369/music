// VguiHost.cpp: vgui 窗口宿主实现。
//
#include "VguiHost.h"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>

#include <vgui/backend/vgui_sdl3.h>
#include <vgui/vgui.h>

namespace music::ui {
namespace {

// 0xAARRGGBB
constexpr vgui_color kBackground = 0xFF0F1218;
constexpr vgui_color kTopBar = 0xFF12161E;
constexpr vgui_color kSideBar = 0xFF141924;
constexpr vgui_color kPlayerBar = 0xFF171C27;
constexpr vgui_color kCard = 0xFF151A24;
constexpr vgui_color kText = 0xFFE8EBF2;
constexpr vgui_color kMuted = 0xFF98A2B6;
constexpr vgui_color kAccent = 0xFF4C8DFF;
constexpr vgui_color kSelection = 0xFF243B66;

// vcpkg 的 fontconfig 在 Windows 上没有编译默认配置路径。构建时会把
// etc/fonts 复制到可执行文件旁的 fonts/，这里在首次使用字体前指向它。
void configure_fontconfig()
{
#if defined(_WIN32)
	char* base = const_cast<char*>(SDL_GetBasePath());
	if (!base)
		return;

	std::error_code error;
	const std::filesystem::path conf =
		std::filesystem::path(base) / "fonts" / "fonts.conf";
	SDL_free(base);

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
	theme.panel_border = 0xFF232936;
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
	theme.checkmark = 0xFFFFFFFF;
	theme.switch_thumb = 0xFFFFFFFF;
	theme.list_bg = 0xFF111621;
	theme.list_border = 0xFF232936;
	theme.row_text = kText;
	theme.row_hover = 0xFF1E2532;
	theme.row_selected = kSelection;
	theme.row_selected_text = 0xFFFFFFFF;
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

vgui_widget* add_nav_button(vgui_widget* parent, const char* text)
{
	vgui_widget* button = vgui_widget_add(parent, VGUI_BUTTON, text);
	vgui_widget_set_size(button, 0.0f, 36.0f);
	vgui_widget_set_rounding(button, 8.0f);
	vgui_widget_set_text_align(button, 0.0f, 0.5f);
	return button;
}

struct Shell {
	vgui_widget* play_button = nullptr;
	vgui_widget* now_playing = nullptr;
	vgui_widget* status = nullptr;
	bool playing = false;
};

void on_play_click(vgui_widget* widget, const vgui_event* event, void* user)
{
	(void)widget;
	auto* shell = static_cast<Shell*>(user);
	if (!shell || event->type != VGUI_EVENT_CLICK)
		return;

	shell->playing = !shell->playing;
	vgui_widget_set_text(shell->play_button, shell->playing ? "暂停" : "播放");
	vgui_widget_set_text(shell->status, shell->playing ? "演示状态：播放中" : "演示状态：已暂停");
}

void on_scan_click(vgui_widget* widget, const vgui_event* event, void* user)
{
	(void)widget;
	auto* shell = static_cast<Shell*>(user);
	if (!shell || event->type != VGUI_EVENT_CLICK)
		return;
	vgui_widget_set_text(shell->status, "扫描功能将在曲库阶段接入");
}

void build_shell(vgui_context* ui, Shell& shell)
{	vgui_widget* root = vgui_root(ui);
	vgui_widget_set_layout(root, VGUI_LAYOUT_COLUMN);
	vgui_widget_set_align_items(root, VGUI_ALIGN_STRETCH);
	vgui_widget_set_gap(root, 0.0f);
	vgui_widget_set_background(root, kBackground);

	// ---- 顶栏 ----
	vgui_widget* top = vgui_widget_add(root, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(top, VGUI_LAYOUT_ROW);
	vgui_widget_set_align_items(top, VGUI_ALIGN_CENTER);
	vgui_widget_set_size(top, 0.0f, 58.0f);
	vgui_widget_set_padding(top, 20.0f, 0.0f, 20.0f, 0.0f);
	vgui_widget_set_gap(top, 10.0f);
	vgui_widget_set_background(top, kTopBar);

	add_label(top, "music", 20.0f, kText);
	add_label(top, "本地音乐库", 13.0f, kMuted);

	vgui_widget* top_spacer = vgui_widget_add(top, VGUI_PANEL, nullptr);
	vgui_widget_set_grow(top_spacer, 1.0f);

	vgui_widget* scan_button = vgui_widget_add(top, VGUI_BUTTON, "扫描曲库");
	vgui_widget_set_size(scan_button, 96.0f, 32.0f);
	vgui_widget_set_rounding(scan_button, 8.0f);

	// ---- 主体：侧边栏 + 内容区 ----
	vgui_widget* body = vgui_widget_add(root, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(body, VGUI_LAYOUT_ROW);
	vgui_widget_set_align_items(body, VGUI_ALIGN_STRETCH);
	vgui_widget_set_grow(body, 1.0f);
	vgui_widget_set_gap(body, 0.0f);

	vgui_widget* side = vgui_widget_add(body, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(side, VGUI_LAYOUT_COLUMN);
	vgui_widget_set_align_items(side, VGUI_ALIGN_STRETCH);
	vgui_widget_set_size(side, 220.0f, 0.0f);
	vgui_widget_set_padding(side, 14.0f, 16.0f, 14.0f, 16.0f);
	vgui_widget_set_gap(side, 6.0f);
	vgui_widget_set_background(side, kSideBar);

	add_nav_button(side, "首页");
	add_nav_button(side, "歌曲");
	add_nav_button(side, "专辑");
	add_nav_button(side, "艺术家");
	add_nav_button(side, "歌单");
	add_nav_button(side, "队列");
	add_nav_button(side, "设置");

	vgui_widget* content = vgui_widget_add(body, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(content, VGUI_LAYOUT_COLUMN);
	vgui_widget_set_align_items(content, VGUI_ALIGN_STRETCH);
	vgui_widget_set_grow(content, 1.0f);
	vgui_widget_set_padding(content, 28.0f, 26.0f, 28.0f, 26.0f);
	vgui_widget_set_gap(content, 12.0f);
	vgui_widget_set_background(content, kBackground);

	add_label(content, "欢迎使用 music", 28.0f, kText);
	add_label(content, "vgui 已接管窗口、输入与 GPU 绘制。下一步接入音频内核与曲库。",
		14.0f, kMuted);

	vgui_widget* card = vgui_widget_add(content, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(card, VGUI_LAYOUT_COLUMN);
	vgui_widget_set_align_items(card, VGUI_ALIGN_CENTER);
	vgui_widget_set_justify(card, VGUI_JUSTIFY_CENTER);
	vgui_widget_set_grow(card, 1.0f);
	vgui_widget_set_gap(card, 8.0f);
	vgui_widget_set_background(card, kCard);
	vgui_widget_set_rounding(card, 12.0f);

	add_label(card, "曲库为空", 20.0f, kText);
	add_label(card, "点击右上角“扫描曲库”，或把音乐文件拖进窗口", 13.0f, kMuted);

	// ---- 底部播放栏 ----
	vgui_widget* bar = vgui_widget_add(root, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(bar, VGUI_LAYOUT_ROW);
	vgui_widget_set_align_items(bar, VGUI_ALIGN_CENTER);
	vgui_widget_set_size(bar, 0.0f, 92.0f);
	vgui_widget_set_padding(bar, 18.0f, 0.0f, 18.0f, 0.0f);
	vgui_widget_set_gap(bar, 14.0f);
	vgui_widget_set_background(bar, kPlayerBar);

	vgui_widget* cover = vgui_widget_add(bar, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(cover, VGUI_LAYOUT_COLUMN);
	vgui_widget_set_align_items(cover, VGUI_ALIGN_CENTER);
	vgui_widget_set_justify(cover, VGUI_JUSTIFY_CENTER);
	vgui_widget_set_size(cover, 56.0f, 56.0f);
	vgui_widget_set_background(cover, 0xFF233046);
	vgui_widget_set_rounding(cover, 8.0f);
	add_label(cover, "♪", 24.0f, kAccent);

	vgui_widget* info = vgui_widget_add(bar, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(info, VGUI_LAYOUT_COLUMN);
	vgui_widget_set_align_items(info, VGUI_ALIGN_START);
	vgui_widget_set_justify(info, VGUI_JUSTIFY_CENTER);
	vgui_widget_set_grow(info, 1.0f);
	vgui_widget_set_gap(info, 4.0f);
	shell.now_playing = add_label(info, "未在播放", 15.0f, kText);
	shell.status = add_label(info, "选择一首歌曲开始", 12.0f, kMuted);

	vgui_widget* seek = vgui_widget_add(bar, VGUI_SLIDER, nullptr);
	vgui_widget_set_size(seek, 220.0f, 20.0f);
	vgui_widget_set_range(seek, 0.0f, 100.0f);
	vgui_widget_set_step(seek, 0.1f);
	vgui_widget_set_value(seek, 18.0f);
	vgui_widget_set_accent(seek, kAccent);

	vgui_widget* time = add_label(bar, "00:00 / 00:00", 12.0f, kMuted);
	vgui_widget_set_size(time, 112.0f, 20.0f);
	vgui_widget_set_text_align(time, 0.5f, 0.5f);

	shell.play_button = vgui_widget_add(bar, VGUI_BUTTON, "播放");
	vgui_widget_set_size(shell.play_button, 80.0f, 38.0f);
	vgui_widget_set_rounding(shell.play_button, 8.0f);
	vgui_widget_on_event(shell.play_button, on_play_click, &shell);
	vgui_widget_on_event(scan_button, on_scan_click, &shell);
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
	int width = 0;
	int height = 0;
	bool running = false;

	~Impl() { destroy(); }

	static int on_key(vgui_context* ctx, int key, int down, int mods, void* user)
	{
		(void)ctx;
		auto* self = static_cast<Impl*>(user);
		if (self && down && key == 'Q' && (mods & VGUI_MOD_CTRL))
		{
			self->running = false;
			return 1;
		}
		return 0;
	}

	void destroy()
	{
		std::printf("[host] destroy begin\n");
		std::fflush(stdout);
		running = false;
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
		std::printf("[host] destroy end\n");
		std::fflush(stdout);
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
	build_shell(self.ui, self.shell);
	vgui_context_add_key_handler(self.ui, &Impl::on_key, &self);

	self.window->viewport->ui = self.ui;
	self.running = true;
	return true;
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
	std::printf("[host] loop finished after %d frames\n", frames);
	std::fflush(stdout);
	return 0;
}

} // namespace music::ui
