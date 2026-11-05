#pragma once

// 应用图标：程序化生成，不依赖外部素材。
// 蓝底圆角渐变 + 左上高光 + 白色双八分音符，呼应强调色 #4C8DFF。
//
// 同一份绘制代码同时用于：
//   - 运行时窗口/任务栏图标（VguiHost.cpp → SDL_SetWindowIcon）
//   - 生成 exe 的 PE 资源图标（tools/make_icon.cpp → assets/icons/app.ico）
// 两边共用可以保证窗口图标和资源管理器里看到的图标完全一致。

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstddef>
#include <vector>

namespace music::ui {

// 把图标渲染到 rgba（size*size*4 字节，RGBA 顺序，行优先无 padding）。
inline void render_app_icon(int size, std::uint8_t* rgba)
{
	if (!rgba || size <= 0)
		return;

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

	for (int py = 0; py < size; ++py)
	{
		for (int px = 0; px < size; ++px)
		{
			const float x = (px + 0.5f) / S;
			const float y = (py + 0.5f) / S;

			// 圆角方形底板：铺满画布，圆角处透明。
			const float tileD = rbox(x, y, 0.5f, 0.5f, 0.5f, 0.5f, 0.22f, 0.0f);
			const float alpha = std::clamp((aa - tileD) / (2.0f * aa), 0.0f, 1.0f);
			std::uint8_t* p = rgba + (static_cast<std::size_t>(py) * size + px) * 4;
			if (alpha <= 0.0f)
			{
				p[0] = p[1] = p[2] = p[3] = 0;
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

			p[0] = static_cast<std::uint8_t>(std::clamp(r, 0.0f, 1.0f) * 255.0f);
			p[1] = static_cast<std::uint8_t>(std::clamp(g, 0.0f, 1.0f) * 255.0f);
			p[2] = static_cast<std::uint8_t>(std::clamp(b, 0.0f, 1.0f) * 255.0f);
			p[3] = static_cast<std::uint8_t>(alpha * 255.0f);
		}
	}
}

inline std::vector<std::uint8_t> render_app_icon(int size)
{
	std::vector<std::uint8_t> rgba(
		static_cast<std::size_t>(size) * static_cast<std::size_t>(size) * 4, 0);
	render_app_icon(size, rgba.data());
	return rgba;
}

} // namespace music::ui
