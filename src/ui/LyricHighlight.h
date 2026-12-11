#pragma once

#include "library/Lyrics.h"

#include <vgui/vgui.h>

#include <algorithm>
#include <cmath>

namespace music::ui {

// 当前段在整行中的起止像素与已填充宽度。桌面歌词用它做「这一帧进度是否
// 带来可见变化」的判断：起点终点不变时填充宽度随 fraction 线性推进。
struct LyricHighlightSpan {
	float start = 0.0f;
	float end = 0.0f;
	float width = 0.0f;
};

// Measure only the boundaries of the current segment. Both windows still
// shape and draw the whole line, so clipping does not break a ligature.
inline LyricHighlightSpan lyric_highlight_span(vgui_widget* widget,
	const std::string& text, float font_size, float full_width,
	const library::LyricProgress& progress)
{
	const float fraction = std::clamp(progress.fraction, 0.0f, 1.0f);
	if (progress.end_byte == 0)
		return { 0.0f, full_width, full_width * fraction };
	const auto prefix_width = [&](std::size_t bytes) {
		if (bytes == 0)
			return 0.0f;
		if (bytes == text.size())
			return full_width;
		return std::clamp(vgui_widget_measure_text_sized(widget, text.substr(0, bytes).c_str(),
			font_size), 0.0f, full_width);
	};
	const float start = prefix_width(progress.begin_byte);
	const float end = std::max(start, prefix_width(progress.end_byte));
	return { start, end, std::lerp(start, end, fraction) };
}

inline float lyric_highlight_width(vgui_widget* widget, const std::string& text,
	float font_size, float full_width, const library::LyricProgress& progress)
{
	return lyric_highlight_span(widget, text, font_size, full_width, progress).width;
}

} // namespace music::ui
