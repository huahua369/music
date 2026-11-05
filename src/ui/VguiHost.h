// VguiHost.h: vgui 窗口宿主，封装 SDL3 窗口、GPU 设备与帧循环。
//
#pragma once

#include <memory>

namespace music::ui {

class VguiHost {
public:
	VguiHost();
	~VguiHost();

	VguiHost(const VguiHost&) = delete;
	VguiHost& operator=(const VguiHost&) = delete;

	// 创建窗口、GPU 设备和 vgui 控件树。失败时返回 false。
	bool create(const char* title, int width, int height);

	// 运行帧循环。max_frames > 0 时渲染指定帧数后自动退出（冒烟测试用）。
	// 返回进程退出码。
	int run(int max_frames = 0);

private:
	struct Impl;
	std::unique_ptr<Impl> impl_;
};

} // namespace music::ui
