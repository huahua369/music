// Lyrics.cpp: LRC 时间轴歌词解析与同目录歌词文件查找。
//
// 设计取舍：
// - 整篇先解码成 UTF-8 再逐行解析。GBK 的双字节第二字节可能落在 '['、':'、']'
//   等 ASCII 上，按原始字节找标签会把中文歌词切碎。
// - 只解析「行首连续」的 [..] 标签，行中的逐字增强 <mm:ss.xx> 直接剥除，
//   因此 A2/增强型 LRC 会降级成整行歌词而不是乱码。
// - 不依赖正则（MSVC 的 std::regex 在大文件上很慢），手写状态机即可。
#include "library/Lyrics.h"

#include "library/Track.h"

#include <algorithm>
#include <charconv>
#include <cctype>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <system_error>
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
	return true;
}

std::string lower_ascii(std::string_view s)
{
	std::string out(s);
	for (char& c : out)
		c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	return out;
}

void parse_metadata(std::string_view tag, Lyrics& lyrics, double* offset_ms)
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
		if (begin && std::from_chars(begin, end, v).ec == std::errc{})
			*offset_ms = static_cast<double>(negative ? -v : v);
	}
}

// 剥掉逐字增强标签 <mm:ss.xx>，保留其中的文字；非时间格式的尖括号原样保留。
std::string strip_word_tags(std::string_view text)
{
	std::string out;
	out.reserve(text.size());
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
		const std::size_t close = text.find('>', open + 1);
		if (close == std::string_view::npos)
		{
			out.append(text.substr(open));
			break;
		}
		const std::string_view inner = text.substr(open + 1, close - open - 1);
		double unused = 0.0;
		if (!parse_time_tag(inner, &unused))
			out.append(text.substr(open, close - open + 1));
		pos = close + 1;
	}
	return out;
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

Lyrics parse_lrc(std::string_view text)
{
	Lyrics lyrics;
	double offset_ms = 0.0;
	std::vector<LyricLine> collected;

	std::size_t line_start = 0;
	while (line_start <= text.size())
	{
		const std::size_t newline = text.find('\n', line_start);
		const std::size_t line_end = newline == std::string_view::npos
			? text.size() : newline;
		const std::string_view line = text.substr(line_start, line_end - line_start);

		std::vector<double> times;
		std::size_t pos = 0;
		while (pos < line.size() && line[pos] == '[')
		{
			const std::size_t close = line.find(']', pos + 1);
			if (close == std::string_view::npos)
				break;
			const std::string_view tag = line.substr(pos + 1, close - pos - 1);
			double ms = 0.0;
			if (parse_time_tag(tag, &ms))
				times.push_back(ms);
			else
				parse_metadata(tag, lyrics, &offset_ms);
			pos = close + 1;
		}
		if (!times.empty())
		{
			std::string body = strip_word_tags(line.substr(pos));
			body = std::string(trim_view(body));
			for (const double t : times)
				collected.push_back(LyricLine{ t, body });
		}

		if (newline == std::string_view::npos)
			break;
		line_start = newline + 1;
	}

	lyrics.lines = std::move(collected);
	if (offset_ms != 0.0)
		for (LyricLine& line : lyrics.lines)
			line.time_ms -= offset_ms;
	std::stable_sort(lyrics.lines.begin(), lyrics.lines.end(),
		[](const LyricLine& a, const LyricLine& b)
		{ return a.time_ms < b.time_ms; });
	// 同一时间同一文本的重复行只留一条（有些编辑器会导出重复标签）。
	lyrics.lines.erase(std::unique(lyrics.lines.begin(), lyrics.lines.end(),
		[](const LyricLine& a, const LyricLine& b)
		{ return a.time_ms == b.time_ms && a.text == b.text; }),
		lyrics.lines.end());
	return lyrics;
}

std::string find_lyrics_file(const std::string& audio_path_utf8)
{
	if (audio_path_utf8.empty())
		return {};
	std::error_code ec;
	const fs::path audio = path_from_utf8(audio_path_utf8);
	const fs::path dir = audio.parent_path();
	fs::path stem = audio.stem();
	if (dir.empty() || stem.empty())
		return {};
	static constexpr const char* kExts[] = { ".lrc", ".LRC", ".Lrc" };
	for (const char* ext : kExts)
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
				return path_to_utf8(candidate);
	}
	return {};
}

Lyrics load_lyrics(const std::string& audio_path_utf8)
{
	const std::string file = find_lyrics_file(audio_path_utf8);
	if (file.empty())
		return {};
	std::ifstream input(path_from_utf8(file), std::ios::binary);
	if (!input)
		return {};
	const std::string raw((std::istreambuf_iterator<char>(input)),
		std::istreambuf_iterator<char>());
	if (raw.empty())
		return {};
	Lyrics lyrics = parse_lrc(decode_lyrics_bytes(raw));
	if (!lyrics.lines.empty())
		lyrics.source = file;
	return lyrics;
}

} // namespace music::library
