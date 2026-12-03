// DesktopLyrics.h: 桌面歌词浮层。
//
// 独立的置顶透明窗口，与主窗口共用同一个 GPU 设备，但拥有自己的
// vgui_context / rvg_t。歌词先渲染到离屏纹理，再回读给分层窗口显示；
// 锁定状态下文字区域对鼠标完全透明，只有右上角的锁按钮可点击；解锁后
// 整窗可拖动。
#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include <vgui/vgui.h>

class app_mgr;
class draw_datas_cx;

namespace music::library { struct Lyrics; }

namespace music::ui {

// 桌面歌词外观。颜色统一为 0xAARRGGBB：歌词色只使用 RGB（亮度由绘制端
// 按层级派生）；描边色、文本底色和阴影色保留 alpha，决定各自的透明度。
// 描边宽度与阴影偏移按逻辑像素计。
struct DesktopLyricsStyle {
	bool follow_theme = true;
	std::uint32_t text_color = 0xFF4C8DFF;   // 播放进度经过后的填充色
	std::uint32_t stroke_color = 0xFF7FB8FF; // 文字描边颜色
	float stroke_width = 1.6f;               // 当前行描边宽度
	std::uint32_t shadow_color = 0x9E000000; // 文字阴影颜色
	float shadow_x = 1.6f;                   // 阴影水平偏移
	float shadow_y = 1.6f;                   // 阴影垂直偏移
	std::uint32_t base_color = 0xFFFFFFFF;   // 未播放部分的文字颜色
};

class DesktopLyrics {
public:
	DesktopLyrics();
	~DesktopLyrics();

	DesktopLyrics(const DesktopLyrics&) = delete;
	DesktopLyrics& operator=(const DesktopLyrics&) = delete;

	// 创建透明置顶窗口、独立 vgui 上下文与录制画布。失败时返回 false 并清理。
	bool create(app_mgr* app, font_familys_t* fonts, ovg_ctx_cb* commands);
	void destroy();

	bool valid() const;
	bool enabled() const;
	bool locked() const;

	// 显示/隐藏浮层。隐藏时不参与渲染，窗口保留，重新打开无需重建。
	void set_enabled(bool on);
	void set_locked(bool locked);

	// 更新歌词配色。字段变化时强制下一帧重绘（暂停时也能立即看到效果）。
	void set_style(const DesktopLyricsStyle& style);

	// 恢复上次保存的位置；哨兵值或点不在任何显示器上时回退到主屏底部居中。
	void restore_position(int x, int y);
	// 读取当前窗口位置（窗口不存在时返回最后记录值）。
	void position(int* x, int* y) const;

	// 每帧调用。lyrics 由主界面加载，nullptr 表示未准备好；position_ms 驱动高亮与填充。
	void update(float delta, const std::string& track_path,
		const music::library::Lyrics* lyrics, std::uint64_t lyrics_revision,
		const std::string& track_title, double position_ms,
		double duration_ms, std::uint32_t accent_color);

	// 把上一帧离屏渲染的结果回读并提交给分层窗口。应在开始新一帧前调用；
	// 没有待提交内容时立即返回。
	void present_pending();

	// 录制本帧绘制（clear + vgui_draw）并把离屏 FBO 的绘制列表追加到 out。
	// 只有内容变化且达到重绘间隔时才真正追加；未显示时不做任何事。
	void append_draw_data(draw_datas_cx& out);

	struct Impl;

private:
	std::unique_ptr<Impl> impl_;
};

} // namespace music::ui
