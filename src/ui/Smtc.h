#pragma once

#include <string>

// M6：Windows 系统媒体面板（SMTC）桥。注册后系统媒体面板显示曲目/封面/
// 进度并可控制播放，键盘媒体键（播放/暂停/下一首等）经由 SMTC 生效。
// 初始化失败（如 N 版 Windows 缺组件）时所有调用静默降级为空操作。

namespace music::ui {

class SmtcBridge {
public:
	SmtcBridge() = default;
	~SmtcBridge();
	SmtcBridge(const SmtcBridge&) = delete;
	SmtcBridge& operator=(const SmtcBridge&) = delete;

	// 绑定窗口（HWND）。多次调用无效；失败返回 false。
	bool init(void* hwnd);

	// 面板状态：playing/stopped 二态足够（SMTC 自己渲染暂停图标）。
	void set_status(bool playing);
	// 曲目元数据 + 封面（PNG 文件路径，空则不更新封面）。
	void set_track(const std::string& title, const std::string& artist,
		const std::string& album, const std::string& cover_path);
	// 进度（秒）。播放中由宿主每秒左右刷一次。
	void set_timeline(double position_s, double duration_s);

	// 取走一条面板按钮命令（线程池线程投递，这里逐条出队）：
	// 0=无 1=播放 2=暂停 3=停止 4=下一首 5=上一首
	int pop_command();

private:
	struct Impl;
	Impl* impl_ = nullptr;
};

} // namespace music::ui
