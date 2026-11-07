#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace music::library {

// Windows 上 std::filesystem::path::string() 返回本地代码页（GBK），而本项目
// 全链路（JSON、SDL、播放队列）都使用 UTF-8 字符串，因此路径字符串化必须
// 显式走 u8string()。与 audio/AudioEngine.cpp 的 path_from_utf8 成对使用。
inline std::string path_to_utf8(const std::filesystem::path& p)
{
	const std::u8string u8 = p.u8string();
	if (u8.empty())
		return {};
	return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
}

inline std::filesystem::path path_from_utf8(std::string_view s)
{
	if (s.empty())
		return {};
	return std::filesystem::path(
		std::u8string(reinterpret_cast<const char8_t*>(s.data()), s.size()));
}

// 曲库中的一首曲目。元数据由 TagLib 读取，封面缩略图另存磁盘缓存。
struct Track {
	std::uint64_t id = 0;          // 扫描时分配的库内稳定 id（1-based）
	std::string path;              // UTF-8 绝对路径
	std::string title;
	std::string artist;
	std::string album;
	std::string album_artist;
	std::string genre;
	int year = 0;
	int track_no = 0;
	int disc_no = 0;
	double duration_ms = 0.0;      // 真实时长，来自 TagLib / 解码器
	// 缩略图缓存文件名（covers/ 下的 "<hash>.png"，纯 ASCII）。
	// 空串表示无封面或尚未生成；不存绝对路径，便于整包迁移。
	std::string cover;
	int sample_rate = 0;
	int channels = 0;
	int bitrate = 0;
	// ReplayGain 曲目增益（dB，来自 RG 标签，缺失为 0）；rg_checked 标记
	// 「已解析过 RG」，增量扫描据此决定是否复用旧记录（老曲库升级时
	// 需要重读一次标签才能拿到 RG 值）。
	float rg_track_gain = 0.0f;
	bool rg_checked = false;
	std::string format;            // "mp3" / "flac" / "wav" …
	std::uint64_t file_size = 0;
	std::uint64_t mtime = 0;       // 文件修改时间（Unix 秒）
	std::uint64_t added_at = 0;    // 入库时间（Unix 秒）
	bool missing = false;
	int play_count = 0;
	std::uint64_t last_played_at = 0;
};

// 专辑聚合（扫描后由 tracks 计算，无独立表）。
struct AlbumRef {
	std::string title;
	std::string artist;
	int year = 0;
	int track_count = 0;
	double duration_ms = 0.0;
	std::string cover;            // 取自专辑内第一首有封面的曲目
};

// 艺术家聚合。
struct ArtistRef {
	std::string name;
	int track_count = 0;
	double duration_ms = 0.0;
};

// 当前解码器支持的扩展名（WAV/MP3/FLAC/OGG Vorbis；Opus 待 opusfile 依赖）。
std::vector<std::string> supported_extensions();

} // namespace music::library
