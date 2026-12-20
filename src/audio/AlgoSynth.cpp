#include "audio/AlgoSynth.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <limits>

namespace music::audio {
namespace {

constexpr double kPi = 3.14159265358979323846;

struct Noise {
	std::uint32_t state = 0x9e3779b9u;
	double next()
	{
		state ^= state << 13;
		state ^= state >> 17;
		state ^= state << 5;
		return static_cast<double>(state) / 4294967296.0 * 2.0 - 1.0;
	}
};

double envelope(const VoiceParams& p, double elapsed, double held)
{
	if (elapsed < 0.0)
		return 0.0;
	const double attack = p.attack_ms / 1000.0;
	const double decay = p.decay_ms / 1000.0;
	const double release = p.release_ms / 1000.0;
	if (elapsed < attack)
		return attack <= 0.0 ? 1.0 : elapsed / attack;
	const double after_attack = elapsed - attack;
	if (elapsed < held)
	{
		if (decay <= 0.0)
			return 1.0;
		if (after_attack < decay)
			return 1.0 - (1.0 - p.sustain) * (after_attack / decay);
		return p.sustain;
	}
	const double over = elapsed - held;
	if (release <= 0.0)
		return 0.0;
	return std::max(0.0, p.sustain * (1.0 - over / release));
}

void render_drum(float* out, std::size_t frames, int rate,
	const PreviewNote& note, const VoiceParams& p, const MidiTuningSettings& settings)
{
	const double start = note.start_s * static_cast<double>(rate);
	const double held = (note.start_s + note.duration_s) * static_cast<double>(rate);
	const double tail = p.release_ms / 1000.0 * static_cast<double>(rate);
	const std::size_t first = std::min(frames, static_cast<std::size_t>(start));
	const std::size_t last = std::min(frames,
		static_cast<std::size_t>(held + tail));
	const int kind = ((note.note % 3) + 3) % 3;
	double phase = 0.0;
	Noise noise;
	const double velocity = std::clamp(note.velocity / 127.0, 0.0, 1.0);
	const double left_gain = std::cos((p.pan + 1.0) * kPi / 4.0);
	const double right_gain = std::sin((p.pan + 1.0) * kPi / 4.0);

	for (std::size_t i = first; i < last; ++i)
	{
		const double age = static_cast<double>(i) - start;
		if (age < 0.0)
			continue;
		double env = 0.0;
		if (age < held - start)
			env = std::exp(-age / (8.0 + p.decay_ms * 0.25));
		else
			env = std::exp(-(held - start) / (8.0 + p.decay_ms * 0.25)) *
				std::exp(-(age - (held - start)) / std::max(4.0, tail * 0.2));
		double sample = 0.0;
		if (kind == 0)
		{
			const double sweep = 140.0 * std::exp(-age / (rate * 0.03)) + 48.0;
			phase += 2.0 * kPi * sweep / static_cast<double>(rate);
			sample = std::sin(phase) * env * 1.8;
		}
		else if (kind == 1)
		{
			phase += 2.0 * kPi * 185.0 / static_cast<double>(rate);
			sample = (std::sin(phase) * 0.4 + noise.next() * 0.7) * env;
		}
		else
		{
			sample = noise.next() * env * 0.55;
		}
		const double gain = settings.master_gain * p.level * velocity;
		out[2 * i] += static_cast<float>(sample * gain * left_gain);
		out[2 * i + 1] += static_cast<float>(sample * gain * right_gain);
	}
}

void render_tone(float* out, std::size_t frames, int rate,
	const PreviewNote& note, const VoiceParams& p, const MidiTuningSettings& settings)
{
	const double start = note.start_s * static_cast<double>(rate);
	const double held = (note.start_s + note.duration_s) * static_cast<double>(rate);
	const double tail = p.release_ms / 1000.0 * static_cast<double>(rate);
	const std::size_t first = std::min(frames, static_cast<std::size_t>(start));
	const std::size_t last = std::min(frames,
		static_cast<std::size_t>(held + tail));
	const int harmonics = std::clamp(p.harmonics, 1, 16);
	const double f0 = note_frequency(note.note, settings);
	const double velocity = std::clamp(note.velocity / 127.0, 0.0, 1.0);
	const double left_gain = std::cos((p.pan + 1.0) * kPi / 4.0);
	const double right_gain = std::sin((p.pan + 1.0) * kPi / 4.0);
	const double harmonic_falloff = 3.0 - 2.4 * p.brightness;
	const double cutoff = 120.0 + p.brightness * p.brightness * 14000.0;
	const double filter_a = 1.0 - std::exp(-2.0 * kPi * cutoff /
		static_cast<double>(rate));
	std::vector<double> phases(static_cast<std::size_t>(harmonics), 0.0);
	double filtered = 0.0;

	for (std::size_t i = first; i < last; ++i)
	{
		const double age = static_cast<double>(i) - start;
		if (age < 0.0)
			continue;
		const double seconds = age / static_cast<double>(rate);
		const double env = envelope(p, seconds, note.duration_s);
		if (env <= 0.0)
			continue;
		const double vib = 1.0 + p.vibrato_depth * 0.03 *
			std::sin(2.0 * kPi * p.vibrato_rate * seconds);
		double sum = 0.0;
		for (int h = 1; h <= harmonics; ++h)
		{
			const double detune = std::pow(2.0,
				p.detune_cents / 1200.0 * ((h % 2) ? 1.0 : -1.0));
			const double hz = f0 * static_cast<double>(h) * detune * vib;
			phases[static_cast<std::size_t>(h - 1)] +=
				2.0 * kPi * hz / static_cast<double>(rate);
			sum += std::sin(phases[static_cast<std::size_t>(h - 1)]) /
				std::pow(static_cast<double>(h), harmonic_falloff);
		}
		filtered += filter_a * (sum - filtered);
		const double gain = settings.master_gain * p.level * velocity * env *
			0.95 / std::sqrt(static_cast<double>(harmonics) * 0.25 + 1.0);
		out[2 * i] += static_cast<float>(filtered * gain * left_gain);
		out[2 * i + 1] += static_cast<float>(filtered * gain * right_gain);
	}
}

std::int16_t to_pcm16(double value)
{
	value = std::clamp(value, -1.0, 1.0);
	return static_cast<std::int16_t>(std::lround(value * 32767.0));
}

} // namespace

std::vector<PreviewNote> make_preview_sequence(TimbreFamily family)
{
	std::vector<PreviewNote> notes;
	if (family == TimbreFamily::Drums)
	{
		for (int i = 0; i < 8; ++i)
			notes.push_back({ 0.25 + i * 0.42, 0.16, 36 + (i % 3) * 3,
				i % 2 ? 80 : 110 });
		return notes;
	}
	const int scale[] = { 60, 64, 67, 72, 71, 67, 64, 60 };
	for (int i = 0; i < 8; ++i)
		notes.push_back({ 0.15 + i * 0.42, 0.36, scale[i], 96 });
	for (const int note : { 60, 64, 67 })
		notes.push_back({ 3.60, 0.30, note, 88 });
	return notes;
}

void render_preview(std::vector<float>& out, const MidiTuningSettings& settings,
	TimbreFamily family, double seconds, int sample_rate)
{
	const std::size_t frames = static_cast<std::size_t>(
		std::max(0.0, seconds) * static_cast<double>(sample_rate));
	out.assign(frames * 2, 0.0f);
	const auto notes = make_preview_sequence(family);
	const int index = std::clamp(static_cast<int>(family), 0,
		kTimbreFamilyCount - 1);
	const VoiceParams& p = settings.voices[static_cast<std::size_t>(index)];
	for (const auto& note : notes)
	{
		if (family == TimbreFamily::Drums)
			render_drum(out.data(), frames, sample_rate, note, p, settings);
		else
			render_tone(out.data(), frames, sample_rate, note, p, settings);
	}
	for (auto& sample : out)
		sample = static_cast<float>(std::clamp(static_cast<double>(sample),
			-1.0, 1.0));
}

bool write_preview_wav(const std::filesystem::path& path,
	const MidiTuningSettings& settings, TimbreFamily family, double seconds)
{
	constexpr int rate = 48000;
	std::vector<float> pcm;
	render_preview(pcm, settings, family, seconds, rate);
	const auto frames = static_cast<std::uint32_t>(pcm.size() / 2);
	constexpr std::uint16_t channels = 2;
	const auto block_align = static_cast<std::uint16_t>(channels * 2);
	const std::uint32_t data_bytes = frames * block_align;

	std::ofstream f(path, std::ios::binary);
	if (!f)
		return false;
	const auto put32 = [&f](std::uint32_t v)
	{ f.write(reinterpret_cast<const char*>(&v), 4); };
	const auto put16 = [&f](std::uint16_t v)
	{ f.write(reinterpret_cast<const char*>(&v), 2); };
	f.write("RIFF", 4);
	put32(36 + data_bytes);
	f.write("WAVE", 4);
	f.write("fmt ", 4);
	put32(16);
	put16(1);
	put16(channels);
	put32(static_cast<std::uint32_t>(rate));
	put32(static_cast<std::uint32_t>(rate) * block_align);
	put16(block_align);
	put16(16);
	f.write("data", 4);
	put32(data_bytes);
	for (std::uint32_t i = 0; i < frames; ++i)
	{
		put16(static_cast<std::uint16_t>(to_pcm16(pcm[2 * i])));
		put16(static_cast<std::uint16_t>(to_pcm16(pcm[2 * i + 1])));
	}
	return f.good();
}

} // namespace music::audio
