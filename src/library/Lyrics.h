#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace music::library {

// 一行歌词。time_ms 是相对曲目的可听时间（已应用 [offset:] 校正）。
struct LyricLine {
	double time_ms = 0.0;
	std::string text;
};

// 解析后的 LRC。lines 按时间升序，同一时间戳可有多行（原文 / 译文）。
struct Lyrics {
	static constexpr std::size_t npos = static_cast<std::size_t>(-1);

	std::string title;
	std::string artist;
	std::string album;
	std::string by;
	std::string source;              // 命中的 .lrc 路径（UTF-8），仅 load_lyrics 填
	std::vector<LyricLine> lines;

	bool empty() const noexcept { return lines.empty(); }
	std::size_t size() const noexcept { return lines.size(); }

	// 返回 «最后一行的 time_ms <= ms» 的下标；ms 落在第一行之前时返回 npos
	// （此时 UI 应高亮第 0 行但不算「已唱到」）。
	std::size_t line_at(double ms) const noexcept;
};

// 把 LRC 原始字节解码成 UTF-8 文本：UTF-8 BOM / UTF-16LE、BE BOM /
// 无 BOM 的 UTF-8 / GBK(CP936)。非 Windows 平台对非 UTF-8 原样返回。
std::string decode_lyrics_bytes(std::string_view raw);

// 解析 LRC 文本。支持：
//   [ti:/ar:/al:/by:/offset:] 元数据
//   [mm:ss] [mm:ss.xx] [mm:ss:xx] [mm:ss.xxx] 时间标签（一行可多个）
//   逐字增强 <mm:ss.xx> 标签（降级为整行文本）
//   [offset:+500] 整体时间校正（正值=歌词提前）
// 非法 / 非时间标签静默忽略，乱序行最终按时间稳定排序。
Lyrics parse_lrc(std::string_view text);

// 按曲目路径查找同目录同名 .lrc（含 .LRC / Lrc、Lyrics 子目录），读取并解析。
// 找不到或解析为空时返回空 Lyrics；不抛异常。
Lyrics load_lyrics(const std::string& audio_path_utf8);

// 仅查找文件（供 UI 显示来源 / 自测断言），找不到返回空串。
std::string find_lyrics_file(const std::string& audio_path_utf8);

} // namespace music::library
