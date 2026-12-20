#include "audio/MidiTuning.h"

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace music::audio {
namespace {

double finite_or(double value, double fallback)
{
	return std::isfinite(value) ? value : fallback;
}

double clampd(double value, double lo, double hi, double fallback)
{
	return std::clamp(finite_or(value, fallback), lo, hi);
}

constexpr double kJustRatios[12] = {
	1.0, 16.0 / 15.0, 9.0 / 8.0, 6.0 / 5.0, 5.0 / 4.0, 4.0 / 3.0,
	45.0 / 32.0, 3.0 / 2.0, 8.0 / 5.0, 5.0 / 3.0, 9.0 / 5.0, 15.0 / 8.0,
};

// 从 A 出发的纯五度链：半音 k 对应 k*7 个五度，取 -6..5 的等价 n。
double pythagorean_ratio(int semitone)
{
	int n = (semitone * 7) % 12;
	if (n > 5)
		n -= 12;
	double ratio = std::pow(3.0, static_cast<double>(n));
	while (ratio >= 2.0)
		ratio *= 0.5;
	while (ratio < 1.0)
		ratio *= 2.0;
	return ratio;
}

} // namespace

const char* const kTimbreFamilyNames[kTimbreFamilyCount] = {
	"钢琴", "电钢琴", "风琴", "吉他", "贝斯", "弦乐", "铜管", "簧片",
	"长笛", "合成主音", "合成铺底", "合成效果", "民族", "打击乐", "音效", "鼓组",
};

VoiceParams make_default_voice(TimbreFamily family)
{
	VoiceParams p;
	p.family = family;
	switch (family)
	{
	case TimbreFamily::Piano:
		p.harmonics = 9; p.brightness = 0.48; p.detune_cents = 3.0;
		p.attack_ms = 3.0; p.decay_ms = 320.0; p.sustain = 0.28;
		p.release_ms = 420.0; p.level = 0.78;
		break;
	case TimbreFamily::ElectricPiano:
		p.harmonics = 5; p.brightness = 0.42; p.detune_cents = 6.0;
		p.attack_ms = 6.0; p.decay_ms = 520.0; p.sustain = 0.18;
		p.release_ms = 580.0; p.level = 0.70;
		break;
	case TimbreFamily::Organ:
		p.harmonics = 8; p.brightness = 0.62; p.detune_cents = 0.0;
		p.attack_ms = 12.0; p.decay_ms = 0.0; p.sustain = 0.95;
		p.release_ms = 90.0; p.level = 0.62;
		break;
	case TimbreFamily::Guitar:
		p.harmonics = 7; p.brightness = 0.52; p.detune_cents = 5.0;
		p.attack_ms = 2.0; p.decay_ms = 260.0; p.sustain = 0.25;
		p.release_ms = 180.0; p.level = 0.72;
		break;
	case TimbreFamily::Bass:
		p.harmonics = 4; p.brightness = 0.26; p.detune_cents = 2.0;
		p.attack_ms = 5.0; p.decay_ms = 160.0; p.sustain = 0.70;
		p.release_ms = 120.0; p.level = 0.86;
		break;
	case TimbreFamily::Strings:
		p.harmonics = 10; p.brightness = 0.56; p.detune_cents = 9.0;
		p.attack_ms = 240.0; p.decay_ms = 180.0; p.sustain = 0.82;
		p.release_ms = 420.0; p.vibrato_depth = 0.20; p.level = 0.64;
		break;
	case TimbreFamily::Brass:
		p.harmonics = 9; p.brightness = 0.72; p.detune_cents = 4.0;
		p.attack_ms = 70.0; p.decay_ms = 120.0; p.sustain = 0.78;
		p.release_ms = 200.0; p.level = 0.68;
		break;
	case TimbreFamily::Reed:
		p.harmonics = 6; p.brightness = 0.58; p.detune_cents = 5.0;
		p.attack_ms = 40.0; p.decay_ms = 100.0; p.sustain = 0.75;
		p.release_ms = 160.0; p.level = 0.66;
		break;
	case TimbreFamily::Flute:
		p.harmonics = 3; p.brightness = 0.70; p.detune_cents = 2.0;
		p.attack_ms = 90.0; p.decay_ms = 60.0; p.sustain = 0.88;
		p.release_ms = 180.0; p.vibrato_depth = 0.16; p.level = 0.70;
		break;
	case TimbreFamily::SynthLead:
		p.harmonics = 8; p.brightness = 0.80; p.detune_cents = 12.0;
		p.attack_ms = 10.0; p.decay_ms = 140.0; p.sustain = 0.72;
		p.release_ms = 260.0; p.vibrato_depth = 0.24; p.level = 0.66;
		break;
	case TimbreFamily::SynthPad:
		p.harmonics = 12; p.brightness = 0.40; p.detune_cents = 18.0;
		p.attack_ms = 620.0; p.decay_ms = 300.0; p.sustain = 0.85;
		p.release_ms = 1200.0; p.vibrato_depth = 0.18; p.level = 0.56;
		break;
	case TimbreFamily::SynthEffects:
		p.harmonics = 11; p.brightness = 0.90; p.detune_cents = 28.0;
		p.attack_ms = 180.0; p.decay_ms = 420.0; p.sustain = 0.55;
		p.release_ms = 900.0; p.vibrato_depth = 0.32; p.level = 0.52;
		break;
	case TimbreFamily::Ethnic:
		p.harmonics = 6; p.brightness = 0.46; p.detune_cents = 7.0;
		p.attack_ms = 4.0; p.decay_ms = 380.0; p.sustain = 0.20;
		p.release_ms = 300.0; p.level = 0.74;
		break;
	case TimbreFamily::Percussive:
		p.harmonics = 5; p.brightness = 0.66; p.detune_cents = 3.0;
		p.attack_ms = 2.0; p.decay_ms = 220.0; p.sustain = 0.05;
		p.release_ms = 120.0; p.level = 0.76;
		break;
	case TimbreFamily::SoundEffects:
		p.harmonics = 14; p.brightness = 0.85; p.detune_cents = 35.0;
		p.attack_ms = 300.0; p.decay_ms = 600.0; p.sustain = 0.40;
		p.release_ms = 1500.0; p.vibrato_depth = 0.40; p.level = 0.48;
		break;
	case TimbreFamily::Drums:
		p.harmonics = 2; p.brightness = 0.60; p.detune_cents = 0.0;
		p.attack_ms = 1.0; p.decay_ms = 160.0; p.sustain = 0.0;
		p.release_ms = 60.0; p.level = 0.82;
		break;
	}
	return p;
}

MidiTuningSettings make_default_tuning()
{
	MidiTuningSettings s;
	for (int i = 0; i < kTimbreFamilyCount; ++i)
		s.voices[static_cast<std::size_t>(i)] =
			make_default_voice(static_cast<TimbreFamily>(i));
	return s;
}

void clamp_tuning(MidiTuningSettings& s)
{
	s.a4_hz = clampd(s.a4_hz, 400.0, 500.0, 440.0);
	s.master_gain = clampd(s.master_gain, 0.0, 1.0, 0.8);
	s.current_family = std::clamp(s.current_family, 0, kTimbreFamilyCount - 1);
	const int scale = static_cast<int>(s.scale);
	s.scale = (scale >= 0 && scale <= 2) ? s.scale : TuningSystem::Equal;
	for (auto& p : s.voices)
	{
		const int family = std::clamp(static_cast<int>(p.family), 0,
			kTimbreFamilyCount - 1);
		p.family = static_cast<TimbreFamily>(family);
		p.harmonics = std::clamp(p.harmonics, 1, 16);
		p.brightness = clampd(p.brightness, 0.0, 1.0, 0.5);
		p.detune_cents = clampd(p.detune_cents, 0.0, 50.0, 0.0);
		p.vibrato_depth = clampd(p.vibrato_depth, 0.0, 1.0, 0.0);
		p.vibrato_rate = clampd(p.vibrato_rate, 0.0, 12.0, 5.0);
		p.attack_ms = clampd(p.attack_ms, 0.0, 2000.0, 10.0);
		p.decay_ms = clampd(p.decay_ms, 0.0, 2000.0, 200.0);
		p.sustain = clampd(p.sustain, 0.0, 1.0, 0.6);
		p.release_ms = clampd(p.release_ms, 0.0, 3000.0, 200.0);
		p.pan = clampd(p.pan, -1.0, 1.0, 0.0);
		p.level = clampd(p.level, 0.0, 1.0, 0.7);
	}
}

const char* tuning_system_name(TuningSystem system)
{
	switch (system)
	{
	case TuningSystem::Just: return "纯律";
	case TuningSystem::Pythagorean: return "五度相生";
	default: return "十二平均律";
	}
}

TuningSystem tuning_system_from_index(int index)
{
	if (index == 1)
		return TuningSystem::Just;
	if (index == 2)
		return TuningSystem::Pythagorean;
	return TuningSystem::Equal;
}

double note_frequency(int note, const MidiTuningSettings& settings)
{
	const int offset = note - 69;
	const int semitone = ((offset % 12) + 12) % 12;
	const int octave = static_cast<int>(std::floor(
		static_cast<double>(offset) / 12.0));
	double ratio = 1.0;
	switch (settings.scale)
	{
	case TuningSystem::Just:
		ratio = kJustRatios[static_cast<std::size_t>(semitone)];
		break;
	case TuningSystem::Pythagorean:
		ratio = pythagorean_ratio(semitone);
		break;
	default:
		ratio = std::pow(2.0, static_cast<double>(semitone) / 12.0);
		break;
	}
	return settings.a4_hz * ratio * std::pow(2.0, static_cast<double>(octave));
}

double tuning_combination_log10(const VoiceParams& params)
{
	// 与 UI 滑杆步长一致：只统计实际能拨出来的档位。
	const double steps[] = {
		16.0,                                  // 谐波数 1–16
		101.0,                                 // 亮度 0–1 / 0.01
		51.0,                                  // 失谐 0–50 / 1 cent
		101.0,                                 // 颤音深度 / 0.01
		121.0,                                 // 颤音速率 0–12 / 0.1 Hz
		201.0,                                 // 起音 0–2000 / 10 ms
		201.0,                                 // 衰减
		101.0,                                 // 延音
		301.0,                                 // 释放 0–3000 / 10 ms
		201.0,                                 // 声像 -1–1 / 0.01
		101.0,                                 // 电平
	};
	(void)params;
	double result = 0.0;
	for (double step : steps)
		result += std::log10(step);
	return result;
}

} // namespace music::audio
