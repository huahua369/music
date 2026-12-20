#pragma once

#include <array>

namespace music::audio {

// 调音参数：直接作用于自研算法合成器。
// 十六个族对应 GM 的十六个乐器组；每个独立的 VoiceParams 可单独配置，
// 所以换族不会丢掉上一族调好的参数。

enum class TuningSystem { Equal = 0, Just = 1, Pythagorean = 2 };

enum class TimbreFamily : int {
	Piano = 0,
	ElectricPiano,
	Organ,
	Guitar,
	Bass,
	Strings,
	Brass,
	Reed,
	Flute,
	SynthLead,
	SynthPad,
	SynthEffects,
	Ethnic,
	Percussive,
	SoundEffects,
	Drums,
	Count
};

inline constexpr int kTimbreFamilyCount = static_cast<int>(TimbreFamily::Count);
extern const char* const kTimbreFamilyNames[kTimbreFamilyCount];

// 单个乐器族的可调参数。滑杆步长见 UI；这里存实际值，读取时统一钳制。
struct VoiceParams {
	TimbreFamily family = TimbreFamily::Piano;
	int harmonics = 6;              // 1–16，加法合成的谐波数
	double brightness = 0.55;       // 0–1，控制谐波衰减与低通截止
	double detune_cents = 4.0;      // 0–50，相邻失谐
	double vibrato_depth = 0.12;    // 0–1，音高/音量颤音深度
	double vibrato_rate = 5.0;      // 0–12 Hz
	double attack_ms = 8.0;         // 0–2000
	double decay_ms = 180.0;        // 0–2000
	double sustain = 0.60;          // 0–1
	double release_ms = 240.0;      // 0–3000
	double pan = 0.0;               // -1 左 … +1 右
	double level = 0.70;            // 0–1
};

struct MidiTuningSettings {
	double a4_hz = 440.0;                       // 400–500
	TuningSystem scale = TuningSystem::Equal;
	double master_gain = 0.80;                  // 0–1
	int current_family = 0;                     // 0–15，UI 当前选中的族
	std::array<VoiceParams, kTimbreFamilyCount> voices{};
};

// 每族给一组听感上有区分度的默认值；Drums 走噪声/瞬态合成。
VoiceParams make_default_voice(TimbreFamily family);
MidiTuningSettings make_default_tuning();
void clamp_tuning(MidiTuningSettings& settings);

const char* tuning_system_name(TuningSystem system);
TuningSystem tuning_system_from_index(int index);

// MIDI 音符号 → 频率。A4=69；三套律制都以 a4_hz 为基准。
double note_frequency(int note, const MidiTuningSettings& settings);

// 面板展示用：每个族的可调项数 × 16 族，以及按滑杆档位估算的组合数量级。
inline constexpr int kVoiceParamCount = 11;
double tuning_combination_log10(const VoiceParams& params);

} // namespace music::audio
