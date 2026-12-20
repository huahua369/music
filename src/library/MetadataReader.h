#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace music::library {

struct Track;

// 读取曲库元数据：TagLib 读取真实标签（ID3 / Vorbis Comment / MP4 / FLAC）
// 与音频属性，文件名启发式只补标签缺失的字段，Decoder 补齐缺失的时长等信息。
//
// 路径按 std::filesystem::path 传递（Windows 下为宽字符），中文路径不会经过
// 本地代码页；返回的 Track.path 恒为 UTF-8。
Track read_metadata(const std::filesystem::path& path);

// 把 tags 中的标题/艺术家/专辑/专辑艺术家/流派/年份/音轨号/碟号写回文件标签
// （空字段/年份与音轨号为 0 表示清空）。失败返回 false 并在 error 说明原因
// （如该格式没有可写标签、文件只读）。只写标签，不动音频数据。
bool write_tags(const std::filesystem::path& path, const Track& tags,
	std::string* error = nullptr);

// 写入/清除内嵌封面（TagLib PICTURE 统一接口）。image_bytes 为空 = 移除内嵌封面；
// mime_type 如 "image/png"。失败返回 false 并在 error 说明原因。
bool write_cover(const std::filesystem::path& path,
	const std::vector<std::uint8_t>& image_bytes, const std::string& mime_type,
	std::string* error = nullptr);

} // namespace music::library
