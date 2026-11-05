// VguiHost.cpp: vgui 窗口宿主实现。
//
#include "VguiHost.h"

#include "audio/AudioEngine.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>

#include <vgui/backend/vgui_sdl3.h>
#include <vgui/file_dialog.h>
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
	// SDL3 的 base path 是内部缓存，SDL_Quit() 会自行释放，不能在这里 SDL_free。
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
	music::audio::AudioEngine* audio = nullptr;
	vgui_widget* play_button = nullptr;
	vgui_widget* now_playing = nullptr;
	vgui_widget* status = nullptr;
	vgui_widget* seek = nullptr;
	vgui_widget* time = nullptr;
	vgui_widget* volume = nullptr;

	bool seeking = false;
	double slider_duration_ms = -1.0;
	std::string shown_title;
	std::string shown_status;
	std::string shown_time;
	std::string shown_play;
	std::string notice;
	Uint64 notice_until = 0;
};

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

// vgui_widget_set_text() 会让控件重新排版；只在文本变化时写入。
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

void refresh_player(Shell& shell)
{
	if (!shell.audio)
		return;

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
		case music::audio::PlayerState::Stopped:
			status = "选择一首歌曲开始";
			break;
		case music::audio::PlayerState::Loading:
			status = "正在加载…";
			break;
		case music::audio::PlayerState::Playing:
			status = "播放中";
			break;
		case music::audio::PlayerState::Paused:
			status = "已暂停";
			break;
		case music::audio::PlayerState::Ended:
			status = "播放结束";
			break;
		case music::audio::PlayerState::Error:
			break;
		}
	}
	set_text(shell.status, shell.shown_status, status);

	const bool active = snap.state == music::audio::PlayerState::Playing ||
		snap.state == music::audio::PlayerState::Loading;
	set_text(shell.play_button, shell.shown_play,
		active ? "暂停" : (snap.state == music::audio::PlayerState::Ended ? "重播" : "播放"));

	if (snap.duration_ms > 0.0)
	{
		if (std::fabs(shell.slider_duration_ms - snap.duration_ms) > 0.5)
		{
			shell.slider_duration_ms = snap.duration_ms;
			vgui_widget_set_range(shell.seek, 0.0f,
				static_cast<float>(snap.duration_ms));
		}
		if (!shell.seeking)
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
	if (shell.seeking && snap.duration_ms > 0.0)
		shown_position = vgui_widget_get_value(shell.seek);
	set_text(shell.time, shell.shown_time,
		format_time(shown_position) + " / " + format_time(snap.duration_ms));
}

void pick_audio_file(Shell& shell)
{
	vgui::file_dialog_options options;
	options.title = "打开音频文件";
	options.accept_label = "打开";
	options.cancel_label = "取消";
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
			if (target->audio)
				target->audio->play_file(result.path());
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
		pick_audio_file(*shell);
		return;
	}
	shell->audio->toggle_pause();
}

void on_scan_click(vgui_widget* widget, const vgui_event* event, void* user)
{
	(void)widget;
	if (event->type != VGUI_EVENT_CLICK)
		return;
	show_notice(*static_cast<Shell*>(user), "曲库扫描将在曲库里程碑接入", 3000);
}

void on_seek_event(vgui_widget* widget, const vgui_event* event, void* user)
{
	auto* shell = static_cast<Shell*>(user);
	if (!shell || !shell->audio)
		return;

	if (event->type == VGUI_EVENT_MOUSE_DOWN)
	{
		shell->seeking = true;
	}
	else if (event->type == VGUI_EVENT_VALUE_CHANGED && shell->seeking)
	{
		// 拖动期间只预览时间，松开后再真正 seek，避免反复清空音频队列。
		const music::audio::Snapshot snap = shell->audio->snapshot();
		set_text(shell->time, shell->shown_time,
			format_time(vgui_widget_get_value(widget)) +
			" / " + format_time(snap.duration_ms));
	}
	else if (event->type == VGUI_EVENT_MOUSE_UP && shell->seeking)
	{
		shell->seeking = false;
		shell->audio->seek(vgui_widget_get_value(widget));
	}
}

void on_volume_value(vgui_widget* widget, float value, void* user)
{
	(void)widget;
	auto* shell = static_cast<Shell*>(user);
	if (shell && shell->audio)
		shell->audio->set_volume(value / 100.0f);
}

void build_shell(vgui_context* ui, Shell& shell)
{
	vgui_widget* root = vgui_root(ui);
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

	vgui_widget* open_button = vgui_widget_add(top, VGUI_BUTTON, "打开音频");
	vgui_widget_set_size(open_button, 100.0f, 32.0f);
	vgui_widget_set_rounding(open_button, 8.0f);
	vgui_widget_on_event(open_button, on_open_click, &shell);

	vgui_widget* scan_button = vgui_widget_add(top, VGUI_BUTTON, "扫描曲库");
	vgui_widget_set_size(scan_button, 96.0f, 32.0f);
	vgui_widget_set_rounding(scan_button, 8.0f);
	vgui_widget_on_event(scan_button, on_scan_click, &shell);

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
	add_label(content, "本地播放已就绪：WAV / MP3 / FLAC，支持进度跳转与音量调节。",
		14.0f, kMuted);

	vgui_widget* card = vgui_widget_add(content, VGUI_PANEL, nullptr);
	vgui_widget_set_layout(card, VGUI_LAYOUT_COLUMN);
	vgui_widget_set_align_items(card, VGUI_ALIGN_CENTER);
	vgui_widget_set_justify(card, VGUI_JUSTIFY_CENTER);
	vgui_widget_set_grow(card, 1.0f);
	vgui_widget_set_gap(card, 8.0f);
	vgui_widget_set_background(card, kCard);
	vgui_widget_set_rounding(card, 12.0f);

	add_label(card, "从本地文件开始播放", 20.0f, kText);
	add_label(card, "支持 WAV / MP3 / FLAC，点击下方按钮选择文件", 13.0f, kMuted);

	vgui_widget* card_open = vgui_widget_add(card, VGUI_BUTTON, "打开音频文件");
	vgui_widget_set_size(card_open, 132.0f, 36.0f);
	vgui_widget_set_margin(card_open, 0.0f, 10.0f, 0.0f, 0.0f);
	vgui_widget_set_rounding(card_open, 8.0f);
	vgui_widget_on_event(card_open, on_open_click, &shell);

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

	add_label(bar, "音量", 12.0f, kMuted);
	shell.volume = vgui_widget_add(bar, VGUI_SLIDER, nullptr);
	vgui_widget_set_size(shell.volume, 96.0f, 20.0f);
	vgui_widget_set_range(shell.volume, 0.0f, 100.0f);
	vgui_widget_set_step(shell.volume, 1.0f);
	vgui_widget_set_value(shell.volume, 80.0f);
	vgui_widget_set_accent(shell.volume, kAccent);
	vgui_widget_on_value(shell.volume, on_volume_value, &shell);

	shell.play_button = vgui_widget_add(bar, VGUI_BUTTON, "播放");
	vgui_widget_set_size(shell.play_button, 80.0f, 38.0f);
	vgui_widget_set_rounding(shell.play_button, 8.0f);
	vgui_widget_on_event(shell.play_button, on_play_click, &shell);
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
	build_shell(self.ui, self.shell);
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
