#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace music::library {

struct LyricSpan {
	std::size_t end_byte;              // 正文 UTF-8 边界，起点是上一段的结尾
	double start_ms;
	std::optional<double> end_ms;      // 仅缺少行尾标签的最后一段需要推算
	bool end_inferred = false;
};

struct LyricProgress {
	std::size_t begin_byte = 0;
	std::size_t end_byte = 0;           // 两者为 0 表示按整行宽度插值
	float fraction = 0.0f;
};

// 一行歌词。time_ms 是相对曲目的可听时间（已应用 [offset:] 校正）。
struct LyricLine {
	double time_ms = 0.0;
	std::string text;
	std::vector<LyricSpan> spans;
	bool rtl = false;

	LyricProgress progress_at(double position_ms, double next_line_or_track_end_ms) const noexcept;
};

// 有时间轴的 lines 按时间升序；没有时间轴的内嵌歌词只填 plain_lines。
struct Lyrics {
	static constexpr std::size_t npos = static_cast<std::size_t>(-1);

	std::string title;
	std::string artist;
	std::string album;
	std::string by;
	std::string source;              // 命中的 .lrc / .krc 路径（UTF-8），仅 load_lyrics 填
	bool embedded = false;
	std::vector<LyricLine> lines;
	std::vector<std::string> plain_lines;

	bool empty() const noexcept { return lines.empty() && plain_lines.empty(); }
	std::size_t size() const noexcept { return lines.size() + plain_lines.size(); }

	// 返回 «最后一行的 time_ms <= ms» 的下标；ms 落在第一行之前时返回 npos
	// （此时 UI 应高亮第 0 行但不算「已唱到」）。
	std::size_t line_at(double ms) const noexcept;
	// 同一行时间的译文不能盖掉原文的逐字轨。
	std::size_t highlight_at(double ms) const noexcept;
	double end_at(std::size_t index, double track_end_ms) const noexcept;
};

// 把 LRC 原始字节解码成 UTF-8 文本：UTF-8 BOM / UTF-16LE、BE BOM /
// 无 BOM 的 UTF-8 / GBK(CP936)。非 Windows 平台对非 UTF-8 原样返回。
std::string decode_lyrics_bytes(std::string_view raw);

// 解析 LRC 文本。支持：
//   [ti:/ar:/al:/by:/offset:] 元数据
//   [mm:ss] [mm:ss.xx] [mm:ss:xx] [mm:ss.xxx] 时间标签（一行可多个）
//   逐字增强 <mm:ss.xx> 标签（绝对时刻，可选行尾结束标签）
//   [offset:+500] 整体时间校正（正值=歌词提前）
// 非法 / 非时间标签静默忽略，乱序行最终按时间稳定排序。
Lyrics parse_lrc(std::string_view text);

// 同名增强 LRC > 本地逐字 KRC > 普通 LRC > 内嵌标签；也查 Lyrics 子目录。
Lyrics load_lyrics(const std::string& audio_path_utf8);

} // namespace music::library
