#pragma once

#include "audio/MidiTuning.h"

#include <cstdint>
#include <filesystem>
#include <vector>

namespace music::audio {

// 算法合成试听：纯公式生成 float32
// 交错立体声。当前只用于「调音面板」试听，MIDI 正式播放后端保持不变。
struct PreviewNote {
	double start_s = 0.0;
	double duration_s = 0.5;
	int note = 60;
	int velocity = 96;
};

// 每个族一段固定的示范：音阶 + 和弦，鼓族换成节奏型，便于族间试听比较。
std::vector<PreviewNote> make_preview_sequence(TimbreFamily family);

// 纯函数：相同参数与采样率必然产生逐样本相同的输出，便于回归比较。
void render_preview(std::vector<float>& out, const MidiTuningSettings& settings,
	TimbreFamily family, double seconds, int sample_rate = 48000);

// 生成 16-bit PCM WAV，供试听按钮与 --midi-tune-test 使用。
bool write_preview_wav(const std::filesystem::path& path,
	const MidiTuningSettings& settings, TimbreFamily family,
	double seconds = 4.0);

} // namespace music::audio
