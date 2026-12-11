#pragma once

#include <filesystem>

namespace music::library {

struct Track;

// 读取 MIDI 曲目信息：标题取 SMF 轨道名，时长按 tempo 表换算成 48 kHz 帧。
// 只解析文件本身，不加载 FluidSynth 运行时与音色，扫描阶段开销很小。
Track read_midi_metadata(const std::filesystem::path& path);

} // namespace music::library
