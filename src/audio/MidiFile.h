#pragma once

#include <cstdint>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <vector>

namespace music::audio {

// MIDI 统一按 48 kHz 立体声渲染：渲染器直接输出 float32 交错帧，
// 与播放引擎的帧域一致（SMF 时间 → 帧的换算也固定在这个采样率上）。
inline constexpr int kMidiSampleRate = 48000;
// 曲末留 0.5 秒释放尾巴：EOT 时统一收掉长音，避免硬切。
inline constexpr std::uint64_t kMidiTailFrames = kMidiSampleRate / 2;

struct MidiEvent {
	std::uint64_t frame = 0;
	std::uint8_t status = 0;
	std::uint8_t a = 0;
	std::uint8_t b = 0;
};

enum class MidiErrorKind { malformed, unsupported, limit };

struct MidiError : std::runtime_error {
	MidiErrorKind kind;

	MidiError(MidiErrorKind kind_, const char* message);
};

struct MidiSequence {
	std::vector<MidiEvent> events;   // 按时间排序；同一帧按轨道号稳定排序
	std::uint64_t end_frame = 0;     // 最后一个 End of Track 的位置（不含尾巴）
	std::string title;               // SMF 轨道名（meta 0x03），可能为空
	std::uint16_t format = 0;
	std::uint16_t division = 0;      // PPQN
};

// 解析标准 MIDI 文件（格式 0/1，PPQN 时基，≤32 MiB）。collect_events=false
// 时只算时长与标题：曲库扫描走这条路径，不创建渲染器，也不受音色是否
// 安装影响。失败抛 MidiError。
MidiSequence read_midi_file(const std::filesystem::path& path, bool collect_events = true);

// 播放时长（含释放尾巴），与 Decoder::duration_ms() 的口径一致。
inline double midi_duration_ms(const MidiSequence& sequence)
{
	return static_cast<double>(sequence.end_frame + kMidiTailFrames) * 1000.0 /
		static_cast<double>(kMidiSampleRate);
}

} // namespace music::audio
