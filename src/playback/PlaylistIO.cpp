#include "PlaylistIO.h"

#include "PlayQueue.h"
#include "library/Track.h"

#include <algorithm>
#include <fstream>
#include <set>
#include <string_view>

#if defined(_WIN32)
#include <windows.h>
#endif

namespace music::playback {
namespace fs = std::filesystem;

namespace {

bool valid_utf8(std::string_view s)
{
	const auto* p = reinterpret_cast<const unsigned char*>(s.data());
	const auto* end = p + s.size();
	while (p < end)
	{
		const unsigned char c = *p;
		if (c < 0x80)
		{
			++p;
			continue;
		}
		int extra = 0;
		if ((c & 0xE0) == 0xC0)
			extra = 1;
		else if ((c & 0xF0) == 0xE0)
			extra = 2;
		else if ((c & 0xF8) == 0xF0)
			extra = 3;
		else
			return false;
		if (p + extra >= end)
			return false;
		for (int i = 1; i <= extra; ++i)
			if ((p[i] & 0xC0) != 0x80)
				return false;
		p += extra + 1;
	}
	return true;
}

// 老播放列表常被存成系统 ANSI（简中即 GBK）。这里只在整份内容不是合法
// UTF-8 时按本地代码页转一次，避免把正常的 UTF-8 误转。
std::string to_utf8(const std::string& raw)
{
	if (raw.empty() || valid_utf8(raw))
		return raw;
#if defined(_WIN32)
	const int wide_len = MultiByteToWideChar(CP_ACP, 0, raw.data(),
		static_cast<int>(raw.size()), nullptr, 0);
	if (wide_len <= 0)
		return raw;
	std::wstring wide(static_cast<std::size_t>(wide_len), L'\0');
	if (MultiByteToWideChar(CP_ACP, 0, raw.data(), static_cast<int>(raw.size()),
			wide.data(), wide_len) <= 0)
		return raw;
	const int utf8_len = WideCharToMultiByte(CP_UTF8, 0, wide.data(), wide_len,
		nullptr, 0, nullptr, nullptr);
	if (utf8_len <= 0)
		return raw;
	std::string out(static_cast<std::size_t>(utf8_len), '\0');
	WideCharToMultiByte(CP_UTF8, 0, wide.data(), wide_len, out.data(), utf8_len,
		nullptr, nullptr);
	return out;
#else
	return raw;
#endif
}

std::string trim(std::string_view s)
{
	std::size_t begin = 0;
	std::size_t end = s.size();
	auto space = [](char c)
	{
		return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v';
	};
	while (begin < end && space(s[begin]))
		++begin;
	while (end > begin && space(s[end - 1]))
		--end;
	return std::string(s.substr(begin, end - begin));
}

// 生成写进文件的路径行。
// relative=true 时尽量写相对路径：用 proximate 而不是 relative，因为 missing
// 的曲目在磁盘上已不存在，relative 会直接报错；proximate 退化成词法计算，
// 结果一样但不要求文件存在。跨盘或需要 ../ 跳出时保持绝对路径——写一串
// ../../.. 对「换个地方也能用」毫无帮助，只会更难读。
std::string export_path(const fs::path& list_file, const std::string& utf8_path,
	bool relative, bool* wrote_relative)
{
	if (wrote_relative)
		*wrote_relative = false;
	if (!relative || utf8_path.empty())
		return utf8_path;
	const fs::path base = list_file.parent_path();
	if (base.empty())
		return utf8_path;

	std::error_code ec;
	const fs::path rel = fs::proximate(music::library::path_from_utf8(utf8_path),
		base, ec);
	// 跨盘时 proximate 会原样返回绝对路径，这种不算「写成了相对路径」。
	if (ec || rel.empty() || rel.is_absolute())
		return utf8_path;
	for (const fs::path& part : rel)
		if (part == "..")
			return utf8_path;

	std::string out = music::library::path_to_utf8(rel);
	std::replace(out.begin(), out.end(), '\\', '/');
	if (wrote_relative)
		*wrote_relative = true;
	return out;
}

} // namespace

M3uResult read_m3u8(const fs::path& file)
{
	M3uResult result;
	std::ifstream in(file, std::ios::binary);
	if (!in)
	{
		result.error = "无法打开播放列表";
		return result;
	}
	std::string raw((std::istreambuf_iterator<char>(in)),
		std::istreambuf_iterator<char>());
	in.close();

	// 去 UTF-8 BOM。
	if (raw.size() >= 3 && static_cast<unsigned char>(raw[0]) == 0xEF &&
		static_cast<unsigned char>(raw[1]) == 0xBB &&
		static_cast<unsigned char>(raw[2]) == 0xBF)
		raw.erase(0, 3);
	const std::string text = to_utf8(raw);

	const fs::path base = file.parent_path();
	std::set<std::string> seen;
	std::size_t pos = 0;
	while (pos <= text.size())
	{
		std::size_t line_end = text.find('\n', pos);
		if (line_end == std::string::npos)
			line_end = text.size();
		const std::string line = trim(std::string_view(text).substr(pos,
			line_end - pos));
		pos = line_end + 1;
		if (line.empty() || line[0] == '#')
			continue;

		fs::path p = music::library::path_from_utf8(line);
		if (p.is_relative())
			p = base / p;
		std::error_code ec;
		const fs::path absolute = fs::absolute(p, ec);
		const fs::path final_path = ec ? p : absolute;

		++result.total;
		if (!fs::is_regular_file(final_path, ec))
		{
			++result.missing;
			continue;
		}
		std::string key = music::library::path_to_utf8(final_path);
		if (!seen.insert(key).second)
		{
			++result.duplicates;
			continue;
		}
		result.paths.push_back(std::move(key));
	}

	if (result.total == 0)
		result.error = "播放列表里没有可识别的路径";
	return result;
}

bool write_m3u8(const fs::path& file, const std::vector<M3uEntry>& entries,
	std::string* error, bool relative, M3uWriteStats* stats)
{
	if (stats)
		*stats = {};

	std::error_code ec;
	const fs::path dir = file.parent_path();
	if (!dir.empty())
	{
		fs::create_directories(dir, ec);
		if (ec)
		{
			if (error)
				*error = "无法创建目录";
			return false;
		}
	}

	std::ofstream out(file, std::ios::binary | std::ios::trunc);
	if (!out)
	{
		if (error)
			*error = "无法写入文件";
		return false;
	}

	out << "\xEF\xBB\xBF" "#EXTM3U\r\n";
	for (const M3uEntry& entry : entries)
	{
		if (entry.path.empty())
			continue;
		// 标题只做参考（其它播放器展示用），读回来仍以曲库元数据为准。
		const std::string title =
			entry.title.empty() ? title_from_path(entry.path) : entry.title;
		const long long seconds = entry.duration_ms > 0
			? static_cast<long long>(entry.duration_ms / 1000.0 + 0.5) : -1;
		bool wrote_relative = false;
		const std::string line = export_path(file, entry.path, relative,
			&wrote_relative);
		if (stats)
		{
			++stats->written;
			if (wrote_relative)
				++stats->relative;
			else
				++stats->absolute;
		}
		out << "#EXTINF:" << seconds << ',' << title << "\r\n";
		out << line << "\r\n";
	}
	out.flush();
	const bool ok = static_cast<bool>(out);
	if (!ok && error)
		*error = "写入过程中出错";
	return ok;
}

bool write_m3u8(const fs::path& file, const std::vector<std::string>& paths,
	std::string* error, bool relative, M3uWriteStats* stats)
{
	std::vector<M3uEntry> entries;
	entries.reserve(paths.size());
	for (const std::string& path : paths)
		entries.push_back(M3uEntry{ path, {}, -1 });
	return write_m3u8(file, entries, error, relative, stats);
}

} // namespace music::playback
