#pragma once

#include <filesystem>
#include <string>

namespace music::library {

struct Track;

// 读取曲库元数据：TagLib 读取真实标签（ID3 / Vorbis Comment / MP4 / FLAC）
// 与音频属性，文件名启发式只补标签缺失的字段，Decoder 补齐缺失的时长等信息。
//
// 路径按 std::filesystem::path 传递（Windows 下为宽字符），中文路径不会经过
// 本地代码页；返回的 Track.path 恒为 UTF-8。
Track read_metadata(const std::filesystem::path& path);

} // namespace music::library
