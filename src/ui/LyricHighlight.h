#pragma once

#include "library/Lyrics.h"

#include <vgui/vgui.h>

#include <algorithm>
#include <cmath>

namespace music::ui {

// Measure only the boundaries of the current segment. Both windows still
// shape and draw the whole line, so clipping does not break a ligature.
inline float lyric_highlight_width(vgui_widget* widget, const std::string& text,
	float font_size, float full_width, const library::LyricProgress& progress)
{
	if (progress.end_byte == 0)
		return full_width * progress.fraction;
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
	return std::lerp(start, end, progress.fraction);
}

} // namespace music::ui
