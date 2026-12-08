// Lyrics.cpp: LRC / KRC 时间轴解析、同名歌词文件及音频歌词标签读取。
//
// 设计取舍：
// - 整篇先解码成 UTF-8 再逐行解析。GBK 的双字节第二字节可能落在 '['、':'、']'
//   等 ASCII 上，按原始字节找标签会把中文歌词切碎。
// - 行首 [..] 建立行时间，行中 <..> 建立可选逐字时间轴；无效时间轴回退到整行。
// - 不依赖正则（MSVC 的 std::regex 在大文件上很慢），手写状态机即可。
#include "library/Lyrics.h"

#include "library/Track.h"

#include <taglib/fileref.h>
#include <taglib/flacfile.h>
#include <taglib/id3v2tag.h>
#include <taglib/tfilestream.h>
#include <taglib/tpropertymap.h>
#include <unicode/uchar.h>
#include <unicode/utf8.h>
#include <zlib.h>

#include <algorithm>
#include <charconv>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <optional>
#include <string>
#include <system_error>
#include <unordered_map>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace music::library {
namespace {

namespace fs = std::filesystem;

// 多个时间标签会复制同一句；分别限制输入、行数与展开后的正文。
constexpr std::size_t kLyricTextLimit = 1024 * 1024;
constexpr std::size_t kLyricRowLimit = 4096;
constexpr std::size_t kSpanLineBytes = 4096;
constexpr std::size_t kSpanLineLimit = 256;
constexpr std::size_t kSpanTotalLimit = 32768;
constexpr unsigned char kKrcMask[] = {
	0x40, 0x47, 0x61, 0x77, 0x5e, 0x32, 0x74, 0x47,
	0x51, 0x36, 0x31, 0x2d, 0xce, 0xd2, 0x6e, 0x69
};

bool is_digit(char c) { return c >= '0' && c <= '9'; }

std::string_view trim_view(std::string_view s)
{
	while (!s.empty() && (std::isspace(static_cast<unsigned char>(s.front())) ||
		s.front() == '\r'))
		s.remove_prefix(1);
	while (!s.empty() && (std::isspace(static_cast<unsigned char>(s.back())) ||
		s.back() == '\r'))
		s.remove_suffix(1);
	return s;
}

std::string_view take_line(std::string_view& text)
{
	const auto end = text.find_first_of("\r\n");
	const auto line = text.substr(0, end);
	if (end == std::string_view::npos)
		text = {};
	else
		text.remove_prefix(end + (text.substr(end, 2) == "\r\n" ? 2 : 1));
	return line;
}

// 只接受非负十进制（可带小数点），拒绝科学计数法与杂字符。
bool parse_decimal(std::string_view s, double* out)
{
	if (!out || s.empty())
		return false;
	double value = 0.0;
	double scale = 0.1;
	bool any = false;
	bool frac = false;
	for (const char c : s)
	{
		if (is_digit(c))
		{
			any = true;
			if (frac)
			{
				value += static_cast<double>(c - '0') * scale;
				scale *= 0.1;
			}
			else
			{
				value = value * 10.0 + static_cast<double>(c - '0');
			}
		}
		else if (c == '.' && !frac && any)
		{
			frac = true;
		}
		else
		{
			return false;
		}
	}
	if (!any)
		return false;
	*out = value;
	return true;
}

// [mm:ss] / [mm:ss.xx] / [mm:ss:xx]（第二处冒号按百分秒处理）
bool parse_time_tag(std::string_view tag, double* out_ms)
{
	if (!out_ms || tag.empty() || !is_digit(tag[0]))
		return false;
	const std::size_t colon = tag.find(':');
	if (colon == std::string_view::npos || colon == 0)
		return false;
	double minutes = 0.0;
	if (!parse_decimal(tag.substr(0, colon), &minutes))
		return false;
	std::string seconds(tag.substr(colon + 1));
	if (const std::size_t second_colon = seconds.find(':');
		second_colon != std::string::npos)
		seconds[second_colon] = '.';
	double secs = 0.0;
	if (!parse_decimal(seconds, &secs))
		return false;
	*out_ms = (minutes * 60.0 + secs) * 1000.0;
	return std::isfinite(*out_ms);
}

std::string lower_ascii(std::string_view s)
{
	std::string out(s);
	for (char& c : out)
		c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	return out;
}

void parse_metadata(std::string_view tag, Lyrics& lyrics, double* offset_ms,
	std::int64_t max_offset = (std::numeric_limits<std::int64_t>::max)())
{
	const std::size_t colon = tag.find(':');
	if (colon == std::string_view::npos)
		return;
	const std::string key = lower_ascii(tag.substr(0, colon));
	const std::string_view value = trim_view(tag.substr(colon + 1));
	if (key == "ti")
		lyrics.title = std::string(value);
	else if (key == "ar")
		lyrics.artist = std::string(value);
	else if (key == "al")
		lyrics.album = std::string(value);
	else if (key == "by")
		lyrics.by = std::string(value);
	else if (key == "offset")
	{
		// [offset:+500] 单位毫秒；LRC 惯例是正值让歌词整体提前。
		std::int64_t v = 0;
		std::string_view num = value;
		bool negative = false;
		if (!num.empty() && (num.front() == '+' || num.front() == '-'))
		{
			negative = num.front() == '-';
			num.remove_prefix(1);
		}
		const char* begin = num.data();
		const char* end = begin + num.size();
		if (!num.empty() && is_digit(num.front()))
			if (const auto parsed = std::from_chars(begin, end, v);
				parsed.ec == std::errc{} && parsed.ptr == end && v <= max_offset)
				*offset_ms = (negative ? -1.0 : 1.0) * static_cast<double>(v);
	}
}

bool valid_utf8(std::string_view text);

bool is_a2_time(std::string_view tag)
{
	const auto colon = tag.find(':');
	const auto minutes = tag.substr(0, colon);
	if (colon == std::string_view::npos || !std::all_of(minutes.begin(), minutes.end(), is_digit))
		return false;
	const auto seconds = tag.substr(colon + 1);
	const auto dot = seconds.find('.');
	const auto whole = seconds.substr(0, dot);
	if (whole.empty() || whole.size() > 2 || (whole.size() == 2 && whole[0] > '5') ||
		!std::all_of(whole.begin(), whole.end(), is_digit))
		return false;
	if (dot == std::string_view::npos)
		return true;
	const auto part = seconds.substr(dot + 1);
	return !part.empty() && part.size() <= 3 && std::all_of(part.begin(), part.end(), is_digit);
}

bool looks_like_time(std::string_view tag)
{
	const auto colon = tag.find(':');
	return colon != 0 && colon != std::string_view::npos &&
		std::all_of(tag.begin(), tag.begin() + colon, is_digit) &&
		(tag.size() == colon + 1 || is_digit(tag[colon + 1]));
}

bool lyric_rtl(std::string_view valid_text)
{
	const auto* bytes = reinterpret_cast<const std::uint8_t*>(valid_text.data());
	for (int32_t i = 0, size = static_cast<int32_t>(valid_text.size()); i < size;)
	{
		UChar32 cp;
		U8_NEXT(bytes, i, size, cp);
		switch (u_charDirection(cp))
		{
		case U_LEFT_TO_RIGHT: return false;
		case U_RIGHT_TO_LEFT:
		case U_RIGHT_TO_LEFT_ARABIC: return true;
		default: break;
		}
	}
	return false;
}

void finish_lyric_body(LyricLine& line, bool usable)
{
	const auto trimmed = trim_view(line.text);
	const auto prefix = static_cast<std::size_t>(trimmed.data() - line.text.data());
	if (usable && !trimmed.empty() && trimmed.size() <= kSpanLineBytes && valid_utf8(trimmed))
	{
		for (auto& span : line.spans)
			span.end_byte = std::clamp(span.end_byte, prefix, prefix + trimmed.size()) - prefix;
		std::size_t last = 0;
		std::erase_if(line.spans, [&](const LyricSpan& span) {
			const bool empty = span.end_byte == last;
			last = span.end_byte;
			return empty;
		});
		if (line.spans.size() > kSpanLineLimit ||
			std::any_of(line.spans.begin(), line.spans.end(), [&](const LyricSpan& span) {
				return span.end_byte < trimmed.size() &&
					(static_cast<unsigned char>(trimmed[span.end_byte]) & 0xC0u) == 0x80u;
			}))
			line.spans.clear();
		if (!line.spans.empty())
			line.rtl = lyric_rtl(trimmed);
	}
	else
		line.spans.clear();
	if (trimmed.size() != line.text.size())
		line.text = std::string(trimmed);
}

// 剥离时间标签，并且仅在时序可用时保留正文片段。绝对时间先按首个行戳记录。
LyricLine parse_lyric_body(std::string_view text, double line_ms)
{
	LyricLine line;
	line.time_ms = line_ms;
	std::string& out = line.text;
	out.reserve(text.size());
	double start = line_ms;
	bool tagged = false;
	bool usable = true;
	std::size_t span_start = 0;
	const auto finish = [&](std::optional<double> end) {
		if (out.size() == span_start || !usable)
			return;
		// 首尾空白至多额外占两段，最后再按裁剪后的正文计量。
		if (line.spans.size() == kSpanLineLimit + 2)
			usable = false;
		else
			line.spans.push_back({out.size(), start, end});
		span_start = out.size();
	};
	std::size_t pos = 0;
	while (pos < text.size())
	{
		const std::size_t open = text.find('<', pos);
		if (open == std::string_view::npos)
		{
			out.append(text.substr(pos));
			break;
		}
		out.append(text.substr(pos, open - pos));
		const std::size_t close = text.find_first_of("<>", open + 1);
		if (close == std::string_view::npos)
		{
			out.append(text.substr(open));
			if (looks_like_time(text.substr(open + 1)))
				usable = false;
			break;
		}
		const std::string_view inner = text.substr(open + 1, close - open - 1);
		if (text[close] == '<')
		{
			out.append(text.substr(open, close - open));
			if (looks_like_time(inner))
				usable = false;
			pos = close;
			continue;
		}
		double time = 0.0;
		if (!parse_time_tag(inner, &time))
		{
			out.append(text.substr(open, close - open + 1));
			if (looks_like_time(inner))
				usable = false;
		}
		else
		{
			tagged = true;
			usable = usable && is_a2_time(inner) && time >= start;
			finish(time);
			start = time;
		}
		pos = close + 1;
	}
	finish(std::nullopt);
	finish_lyric_body(line, usable && tagged);
	return line;
}

bool valid_utf8(std::string_view s)
{
	std::size_t i = 0;
	while (i < s.size())
	{
		const unsigned char c = static_cast<unsigned char>(s[i]);
		if (c < 0x80u)
		{
			++i;
			continue;
		}
		std::size_t need = 0;
		std::uint32_t code = 0;
		if (c >= 0xC2u && c <= 0xDFu) { need = 1; code = c & 0x1Fu; }
		else if (c >= 0xE0u && c <= 0xEFu) { need = 2; code = c & 0x0Fu; }
		else if (c >= 0xF0u && c <= 0xF4u) { need = 3; code = c & 0x07u; }
		else
			return false;
		if (i + need >= s.size())
			return false;
		for (std::size_t k = 1; k <= need; ++k)
		{
			const unsigned char cc = static_cast<unsigned char>(s[i + k]);
			if ((cc & 0xC0u) != 0x80u)
				return false;
			code = (code << 6) | (cc & 0x3Fu);
		}
		// 拒绝过长编码、代理区与 > U+10FFFF。
		if ((need == 2 && code < 0x800u) || (need == 3 && code < 0x10000u) ||
			(code >= 0xD800u && code <= 0xDFFFu) || code > 0x10FFFFu)
			return false;
		i += need + 1;
	}
	return true;
}

void append_utf8(std::string& out, std::uint32_t cp)
{
	if (cp <= 0x7Fu)
	{
		out.push_back(static_cast<char>(cp));
	}
	else if (cp <= 0x7FFu)
	{
		out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
		out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
	}
	else if (cp <= 0xFFFFu)
	{
		out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
		out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
		out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
	}
	else
	{
		out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
		out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
		out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
		out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
	}
}

std::string utf16_to_utf8(const unsigned char* bytes, std::size_t size, bool little)
{
	std::string out;
	out.reserve(size);
	std::uint32_t pending_high = 0;
	for (std::size_t i = 0; i + 1 < size; i += 2)
	{
		const std::uint32_t unit = little
			? (static_cast<std::uint32_t>(bytes[i]) |
				(static_cast<std::uint32_t>(bytes[i + 1]) << 8))
			: (static_cast<std::uint32_t>(bytes[i + 1]) |
				(static_cast<std::uint32_t>(bytes[i]) << 8));
		if (unit >= 0xD800u && unit <= 0xDBFFu)
		{
			pending_high = unit;
			continue;
		}
		std::uint32_t cp = unit;
		if (unit >= 0xDC00u && unit <= 0xDFFFu && pending_high)
		{
			cp = 0x10000u + ((pending_high - 0xD800u) << 10) + (unit - 0xDC00u);
			pending_high = 0;
		}
		else
		{
			pending_high = 0;
		}
		if (cp >= 0xD800u && cp <= 0xDFFFu)
			continue;   // 孤立代理项，丢弃
		append_utf8(out, cp);
	}
	return out;
}

#if defined(_WIN32)
std::string ansi_to_utf8(std::string_view raw, unsigned code_page)
{
	if (raw.empty())
		return {};
	const int raw_len = static_cast<int>(raw.size());
	const int wide_len = MultiByteToWideChar(code_page, 0, raw.data(), raw_len,
		nullptr, 0);
	if (wide_len <= 0)
		return {};
	std::wstring wide(static_cast<std::size_t>(wide_len), L'\0');
	MultiByteToWideChar(code_page, 0, raw.data(), raw_len, wide.data(), wide_len);
	const int utf8_len = WideCharToMultiByte(CP_UTF8, 0, wide.data(), wide_len,
		nullptr, 0, nullptr, nullptr);
	if (utf8_len <= 0)
		return {};
	std::string out(static_cast<std::size_t>(utf8_len), '\0');
	WideCharToMultiByte(CP_UTF8, 0, wide.data(), wide_len,
		out.data(), utf8_len, nullptr, nullptr);
	return out;
}
#endif

} // namespace

std::size_t Lyrics::line_at(double ms) const noexcept
{
	if (lines.empty())
		return npos;
	const auto it = std::upper_bound(lines.begin(), lines.end(), ms,
		[](double value, const LyricLine& line) { return value < line.time_ms; });
	if (it == lines.begin())
		return npos;
	return static_cast<std::size_t>((it - lines.begin()) - 1);
}

std::size_t Lyrics::highlight_at(double ms) const noexcept
{
	const auto at = line_at(ms);
	if (at == npos)
		return at;
	const auto begin = std::lower_bound(lines.begin(), lines.begin() + at, lines[at].time_ms,
		[](const LyricLine& line, double value) { return line.time_ms < value; });
	for (auto i = begin; i != lines.begin() + at + 1; ++i)
	{
		if (!i->spans.empty())
			return static_cast<std::size_t>(i - lines.begin());
	}
	return at;
}

double Lyrics::end_at(std::size_t index, double track_end_ms) const noexcept
{
	const auto next = std::upper_bound(lines.begin() + index, lines.end(), lines[index].time_ms,
		[](double value, const LyricLine& line) { return value < line.time_ms; });
	return next == lines.end() ? track_end_ms : next->time_ms;
}

LyricProgress LyricLine::progress_at(double position, double line_end) const noexcept
{
	const auto fraction = [position](double start, double end) {
		if (position < start)
			return 0.0f;
		return end > start ? static_cast<float>(std::clamp((position - start) / (end - start), 0.0, 1.0)) : 1.0f;
	};
	const double ordinary_end = line_end > time_ms ? line_end : time_ms + 6000.0;
	const double inferred_end = line_end > 0.0 ? line_end : time_ms + 6000.0;
	if (spans.empty() || (!spans.back().end_ms && inferred_end <= spans.back().start_ms))
		return {0, 0, fraction(time_ms, ordinary_end)};
	const auto next = std::upper_bound(spans.begin(), spans.end(), position,
		[](double value, const LyricSpan& span) { return value < span.start_ms; });
	if (next == spans.begin())
		return {};
	const auto current = next - 1;
	const auto begin = current == spans.begin() ? 0 : (current - 1)->end_byte;
	const auto end = current->end_ms.value_or(inferred_end);
	return {begin, current->end_byte, fraction(current->start_ms, end)};
}

std::string decode_lyrics_bytes(std::string_view raw)
{
	const auto* bytes = reinterpret_cast<const unsigned char*>(raw.data());
	if (raw.size() >= 3 && bytes[0] == 0xEFu && bytes[1] == 0xBBu &&
		bytes[2] == 0xBFu)
		return std::string(raw.substr(3));
	if (raw.size() >= 2 && bytes[0] == 0xFFu && bytes[1] == 0xFEu)
		return utf16_to_utf8(bytes + 2, raw.size() - 2, true);
	if (raw.size() >= 2 && bytes[0] == 0xFEu && bytes[1] == 0xFFu)
		return utf16_to_utf8(bytes + 2, raw.size() - 2, false);
	if (valid_utf8(raw))
		return std::string(raw);
#if defined(_WIN32)
	// 中文 Windows 上的老 LRC 绝大多数是 GBK/CP936；先按 GBK 转，
	// 失败再退回系统 ANSI 代码页（某些繁体/日文环境）。
	std::string converted = ansi_to_utf8(raw, 936);
	if (converted.empty())
		converted = ansi_to_utf8(raw, CP_ACP);
	if (!converted.empty())
		return converted;
#endif
	return std::string(raw);
}

namespace {

Lyrics finish_lyric_timeline(Lyrics lyrics, double offset_ms, bool krc = false);

bool has_word_timing(const LyricLine& line)
{
	if (line.spans.empty())
		return false;
	const auto& first = line.spans.front();
	return line.spans.size() > 1 || first.start_ms > line.time_ms ||
		(first.end_ms && !first.end_inferred);
}

bool has_positive_word_duration(const LyricLine& line)
{
	return std::any_of(line.spans.begin(), line.spans.end(), [](const LyricSpan& span) {
		return span.end_ms && *span.end_ms > span.start_ms;
	});
}

template<class Visit>
std::string_view line_tags(std::string_view line, Visit visit)
{
	while (line.starts_with("["))
	{
		const auto close = line.find(']');
		if (close == std::string_view::npos)
			break;
		const auto tag = line.substr(1, close - 1);
		double time = 0.0;
		const bool timed = parse_time_tag(tag, &time);
		if (!visit(tag, timed, time))
			break;
		line.remove_prefix(close + 1);
	}
	return line;
}

std::optional<Lyrics> parse_lrc_bounded(std::string_view text, bool* untimed_text = nullptr)
{
	if (text.size() > kLyricTextLimit || text.find('\0') != std::string_view::npos)
		return std::nullopt;
	Lyrics lyrics;
	double offset_ms = 0.0;
	std::size_t body_bytes = 0;
	std::size_t span_count = 0;

	while (!text.empty())
	{
		const auto line = take_line(text);
		std::vector<double> times;
		bool over_limit = false;
		const auto body_text = line_tags(line, [&](std::string_view tag, bool timed, double ms) {
			if (timed)
			{
				if (times.size() == kLyricRowLimit - lyrics.lines.size())
				{
					over_limit = true;
					return false;
				}
				times.push_back(ms);
			}
			else
				parse_metadata(tag, lyrics, &offset_ms);
			return true;
		});
		if (over_limit)
			return std::nullopt;
		if (!times.empty())
		{
			auto body = parse_lyric_body(body_text, times.front());
			if (body.text.size() > (kLyricTextLimit - body_bytes) / times.size())
				return std::nullopt;
			body_bytes += body.text.size() * times.size();
			if (body.spans.size() > (kSpanTotalLimit - span_count) / times.size())
				body.spans.clear();
			span_count += body.spans.size() * times.size();
			for (const double t : times)
			{
				auto& entry = lyrics.lines.emplace_back(body);
				entry.time_ms = t;
				for (auto& span : entry.spans)
				{
					span.start_ms = t + (span.start_ms - times.front());
					if (span.end_ms)
						*span.end_ms = t + (*span.end_ms - times.front());
				}
				if (!entry.spans.empty() &&
					(!std::isfinite(entry.spans.back().start_ms) ||
						(entry.spans.back().end_ms && !std::isfinite(*entry.spans.back().end_ms))))
					entry.spans.clear();
			}
		}
		else if (untimed_text && !trim_view(body_text).empty())
			*untimed_text = true;
	}

	return finish_lyric_timeline(std::move(lyrics), offset_ms);
}

Lyrics finish_lyric_timeline(Lyrics lyrics, double offset_ms, bool krc)
{
	if (offset_ms != 0.0)
		for (LyricLine& line : lyrics.lines)
		{
			line.time_ms -= offset_ms;
			for (auto& span : line.spans)
			{
				span.start_ms -= offset_ms;
				if (span.end_ms)
					*span.end_ms -= offset_ms;
			}
		}
	std::stable_sort(lyrics.lines.begin(), lyrics.lines.end(),
		[](const LyricLine& a, const LyricLine& b)
		{ return a.time_ms < b.time_ms; });
	// 同一时间同一文本的重复行只留一条（有些编辑器会导出重复标签）。
	auto& lines = lyrics.lines;
	std::vector<bool> duplicate(lines.size());
	std::unordered_map<std::string_view, std::size_t> seen;
	for (std::size_t first = 0; first < lines.size();)
	{
		seen.clear();
		std::size_t end = first + 1;
		while (end < lines.size() && lines[end].time_ms == lines[first].time_ms)
			++end;
		// 两个窗口都使用原时间轴（包括空行）推算缺失的逐字结束。
		if (end < lines.size())
		{
			for (std::size_t i = first; i < end; ++i)
			{
				auto& spans = lines[i].spans;
				if (!spans.empty() && !spans.back().end_ms)
				{
					if (lines[end].time_ms > spans.back().start_ms)
					{
						spans.back().end_ms = lines[end].time_ms;
						spans.back().end_inferred = true;
					}
					else
						spans.clear();
				}
			}
		}
		for (std::size_t i = first; i < end; ++i)
		{
			auto& line = lines[i];
			const auto [previous, fresh] = seen.try_emplace(line.text, i);
			if (fresh)
				continue;
			duplicate[i] = true;
			auto& kept = lines[previous->second];
			const bool positive = krc && has_positive_word_duration(line);
			const bool kept_positive = krc && has_positive_word_duration(kept);
			// 有时长的轨优先，避免先出现的零时长重复记录挡住可用歌词。
			if (positive != kept_positive ? positive :
				!line.spans.empty() && (kept.spans.empty() ||
					(!has_word_timing(kept) && has_word_timing(line)) ||
					(!kept.spans.back().end_ms && line.spans.back().end_ms)))
			{
				kept.spans = std::move(line.spans);
				kept.rtl = line.rtl;
			}
		}
		first = end;
	}
	seen.clear();
	std::size_t index = 0;
	std::erase_if(lines, [&](const LyricLine&) { return duplicate[index++]; });
	return lyrics;
}

bool has_timed_text(const Lyrics& lyrics)
{
	return std::any_of(lyrics.lines.begin(), lyrics.lines.end(),
		[](const LyricLine& line) { return !line.text.empty(); });
}

bool has_word_timing(const Lyrics& lyrics)
{
	return std::any_of(lyrics.lines.begin(), lyrics.lines.end(),
		[](const LyricLine& line) { return has_word_timing(line); });
}

struct KrcInterval {
	std::uint32_t start;
	std::uint32_t duration;
};

bool parse_krc_integer(std::string_view text, std::uint32_t& value)
{
	const auto end = text.data() + text.size();
	const auto parsed = std::from_chars(text.data(), end, value);
	return parsed.ec == std::errc{} && parsed.ptr == end;
}

std::optional<KrcInterval> parse_krc_interval(std::string_view tag, bool word)
{
	const auto comma = tag.find(',');
	if (comma == std::string_view::npos)
		return std::nullopt;
	const auto tail = tag.substr(comma + 1);
	const auto flag_at = tail.find(',');
	if (word)
	{
		if (flag_at == std::string_view::npos)
			return std::nullopt;
		auto flag = tail.substr(flag_at + 1);
		if (flag.starts_with("-") || flag.starts_with("+"))
			flag.remove_prefix(1);
		if (flag.empty() || !std::all_of(flag.begin(), flag.end(), is_digit))
			return std::nullopt;
	}
	KrcInterval interval{};
	if (!parse_krc_integer(tag.substr(0, comma), interval.start) ||
		!parse_krc_integer(word ? tail.substr(0, flag_at) : tail, interval.duration))
		return std::nullopt;
	return interval;
}

bool looks_like_krc_word(std::string_view tag)
{
	const auto comma = tag.find(',');
	if (comma == std::string_view::npos)
		return false;
	const auto tail = tag.substr(comma + 1);
	const auto flag_at = tail.find(',');
	const auto numeric = [](std::string_view token) {
		if (token.starts_with("-") || token.starts_with("+"))
			token.remove_prefix(1);
		return !token.empty() && std::all_of(token.begin(), token.end(), is_digit);
	};
	const bool start = numeric(tag.substr(0, comma));
	const bool duration = numeric(tail.substr(0, flag_at));
	return flag_at == std::string_view::npos ? start && duration : start || duration;
}

LyricLine parse_krc_line(std::string_view body, std::uint32_t start_ms)
{
	LyricLine line;
	line.time_ms = start_ms;
	line.text.reserve(body.size());
	std::optional<KrcInterval> word;
	std::size_t boundary = 0;
	std::uint64_t previous_end = 0;
	bool usable = true;
	const auto finish = [&] {
		if (!usable || line.text.size() == boundary)
			return;
		if (!word || word->start < previous_end || line.spans.size() == kSpanLineLimit + 2)
		{
			usable = false;
			return;
		}
		previous_end = static_cast<std::uint64_t>(word->start) + word->duration;
		line.spans.push_back({line.text.size(),
			static_cast<double>(static_cast<std::uint64_t>(start_ms) + word->start),
			static_cast<double>(start_ms + previous_end)});
	};
	std::size_t pos = 0;
	while (pos < body.size())
	{
		const auto open = body.find('<', pos);
		line.text.append(body.substr(pos, open == std::string_view::npos ? open : open - pos));
		if (open == std::string_view::npos)
			break;
		const auto close = body.find_first_of("<>", open + 1);
		const auto tag = body.substr(open + 1, close == std::string_view::npos ? close : close - open - 1);
		const auto interval = close != std::string_view::npos && body[close] == '>'
			? parse_krc_interval(tag, true) : std::nullopt;
		if (interval)
		{
			finish();
			word = interval;
			boundary = line.text.size();
			pos = close + 1;
		}
		else
		{
			// 普通尖括号照常显示；看起来像坏掉的 KRC 标记时不要合成字时间。
			const bool numeric_tag = looks_like_krc_word(tag);
			const bool bracketed = close != std::string_view::npos && body[close] == '>';
			if (numeric_tag)
				usable = false;
			pos = close == std::string_view::npos ? body.size() : close + bracketed;
			if (!numeric_tag || !bracketed)
				line.text.append(body.substr(open, pos - open));
		}
	}
	finish();
	finish_lyric_body(line, usable && word.has_value());
	return line;
}

Lyrics parse_krc_text(std::string_view text)
{
	if (text.starts_with("\xEF\xBB\xBF"))
		text.remove_prefix(3);
	if (!valid_utf8(text) || text.find('\0') != std::string_view::npos)
		return {};
	Lyrics lyrics;
	double offset_ms = 0.0;
	std::size_t span_count = 0;
	while (!text.empty())
	{
		const auto line = trim_view(take_line(text));
		if (!line.starts_with("["))
			continue;
		const auto close = line.find(']');
		if (close == std::string_view::npos)
			continue;
		const auto tag = line.substr(1, close - 1);
		if (const auto interval = parse_krc_interval(tag, false))
		{
			if (lyrics.lines.size() == kLyricRowLimit)
				return {};
			// 行时长可有出入，逐字渲染以词自己的起点和时长为准。
			auto lyric = parse_krc_line(trim_view(line.substr(close + 1)), interval->start);
			if (lyric.spans.size() > kSpanTotalLimit - span_count)
				lyric.spans.clear();
			span_count += lyric.spans.size();
			lyrics.lines.push_back(std::move(lyric));
		}
		else
			parse_metadata(tag, lyrics, &offset_ms, (std::numeric_limits<std::uint32_t>::max)());
	}
	lyrics = finish_lyric_timeline(std::move(lyrics), offset_ms, /*krc=*/true);
	if (std::none_of(lyrics.lines.begin(), lyrics.lines.end(), has_positive_word_duration))
		return {};
	return lyrics;
}

Lyrics decode_krc(std::string raw)
{
	constexpr std::string_view magic = "krc1";
	if (!raw.starts_with(magic) || raw.size() == magic.size())
		return {};
	auto* payload = reinterpret_cast<unsigned char*>(raw.data()) + magic.size();
	const auto length = static_cast<uLong>(raw.size() - magic.size());
	for (std::size_t i = 0; i < length; ++i)
		payload[i] ^= kKrcMask[i % sizeof(kKrcMask)];
	std::string text(kLyricTextLimit + 1, '\0');
	auto input_size = length;
	auto output_size = static_cast<uLongf>(text.size());
	if (uncompress2(reinterpret_cast<Bytef*>(text.data()), &output_size, payload, &input_size) != Z_OK ||
		input_size != length || output_size > kLyricTextLimit)
		return {};
	return parse_krc_text(std::string_view(text.data(), output_size));
}

Lyrics parse_embedded_text(std::string_view text)
{
	if (text.starts_with("\xEF\xBB\xBF"))
		text.remove_prefix(3);
	text = trim_view(text);
	if (text.empty())
		return {};
	bool untimed_text = false;
	auto timed = parse_lrc_bounded(text, &untimed_text);
	if (!timed)
		return {};
	if (!untimed_text && has_timed_text(*timed))
	{
		timed->embedded = true;
		return std::move(*timed);
	}
	if (!untimed_text && !timed->lines.empty())
		return {};

	Lyrics plain;
	while (!text.empty())
	{
		if (plain.plain_lines.size() == kLyricRowLimit)
			return {};
		auto line = trim_view(take_line(text));
		bool removed_time = false;
		// 混合文本按原顺序显示，去掉可识别的时间标签而不为无时间的行造时间。
		if (!timed->lines.empty())
		{
			const auto body = line_tags(line, [&](std::string_view, bool has_time, double) {
				removed_time = removed_time || has_time;
				return true;
			});
			if (removed_time)
				line = body;
		}
		plain.plain_lines.emplace_back(removed_time ? parse_lyric_body(line, 0.0).text : std::string(trim_view(line)));
	}
	plain.embedded = true;
	return plain;
}

enum class SidecarKind { Lrc, Krc };

Lyrics read_sidecar(const fs::path& path, SidecarKind kind)
{
	std::ifstream input(path, std::ios::binary | std::ios::ate);
	const auto size = input.tellg();
	if (size <= 0 || size > static_cast<std::streamoff>(kLyricTextLimit))
		return {};
	std::string raw(static_cast<std::size_t>(size), '\0');
	if (!input.seekg(0) || !input.read(raw.data(), static_cast<std::streamsize>(raw.size())))
		return {};
	auto lyrics = kind == SidecarKind::Krc ? decode_krc(std::move(raw)) : parse_lrc(decode_lyrics_bytes(raw));
	if (!has_timed_text(lyrics))
		return {};
	lyrics.source = path_to_utf8(path);
	return lyrics;
}

Lyrics lyrics_from_properties(const TagLib::PropertyMap& properties)
{
	const auto read_values = [](const TagLib::StringList& values) -> Lyrics
	{
		for (const auto& value : values)
		{
			// UTF-8 不会比 TagLib 的 UTF-16 代码单元数更少。
			if (value.size() > kLyricTextLimit)
				continue;
			auto lyrics = parse_embedded_text(value.to8Bit(true));
			if (!lyrics.empty())
				return lyrics;
		}
		return {};
	};
	for (const auto* key : { "LYRICS", "UNSYNCEDLYRICS" })
	{
		const auto it = properties.find(key);
		if (it != properties.end())
			if (auto lyrics = read_values(it->second); !lyrics.empty())
				return lyrics;
	}
	// 带描述的 ID3 USLT 经 TagLib 映射为 LYRICS:<描述>。
	for (const auto& [key, values] : properties)
		if (key.startsWith("LYRICS:"))
			if (auto lyrics = read_values(values); !lyrics.empty())
				return lyrics;
	return {};
}

Lyrics load_embedded_lyrics(const fs::path& audio)
{
	// FileRef(path, false) 仍会先尝试以可写方式打开，可能和解码器争用文件。
	TagLib::FileStream stream(audio.c_str(), /*openReadOnly=*/true);
	const TagLib::FileRef ref(&stream, /*readAudioProperties=*/false);
	if (ref.isNull())
		return {};
	if (auto lyrics = lyrics_from_properties(ref.file()->properties()); !lyrics.empty())
		return lyrics;
	// FLAC 的主属性表优先使用 Vorbis Comment，不会合并历史遗留的 ID3v2。
	if (auto* flac = dynamic_cast<TagLib::FLAC::File*>(ref.file()))
		if (const auto* id3 = flac->ID3v2Tag())
			return lyrics_from_properties(id3->properties());
	return {};
}

Lyrics load_sidecar_lyrics(const fs::path& audio, SidecarKind kind)
{
	const auto dir = audio.parent_path();
	const auto stem = audio.stem();
	if (stem.empty())
		return {};
	std::error_code ec;
	static constexpr const char* kLrc[] = { ".lrc", ".LRC", ".Lrc" };
	static constexpr const char* kKrc[] = { ".krc", ".KRC", ".Krc" };
	for (const char* ext : kind == SidecarKind::Krc ? kKrc : kLrc)
	{
		fs::path name = stem;
		name += ext;
		const fs::path candidates[] = {
			dir / name,
			dir / "Lyrics" / name,
			dir / "lyrics" / name,
		};
		for (const fs::path& candidate : candidates)
			if (fs::is_regular_file(candidate, ec) && !ec)
				if (auto lyrics = read_sidecar(candidate, kind); !lyrics.empty())
					return lyrics;
	}
	return {};
}

} // namespace

Lyrics parse_lrc(std::string_view text)
{
	return parse_lrc_bounded(text).value_or(Lyrics{});
}

Lyrics load_lyrics(const std::string& audio_path_utf8)
{
	if (audio_path_utf8.empty())
		return {};
	const auto audio = path_from_utf8(audio_path_utf8);
	auto lrc = load_sidecar_lyrics(audio, SidecarKind::Lrc);
	if (has_word_timing(lrc))
		return lrc;
	if (auto krc = load_sidecar_lyrics(audio, SidecarKind::Krc); !krc.empty())
		return krc;
	if (!lrc.empty())
		return lrc;
	return load_embedded_lyrics(audio);
}

} // namespace music::library
