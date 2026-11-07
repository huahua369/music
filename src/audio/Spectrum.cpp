// Spectrum.cpp: Hann 窗 + Radix-2 FFT + 对数频段能量，供歌词页可视化。
#include "Spectrum.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace music::audio {
namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr float kMinFreq = 30.0f;
constexpr float kMaxFreq = 18000.0f;

struct FftTables {
	std::array<float, kSpectrumFftSize> window{};
	std::array<std::uint32_t, kSpectrumFftSize> bitrev{};
};

const FftTables& fft_tables()
{
	static const FftTables tables = [] {
		FftTables t;
		for (std::size_t i = 0; i < kSpectrumFftSize; ++i)
		{
			const double phase = 2.0 * kPi * static_cast<double>(i) /
				static_cast<double>(kSpectrumFftSize);
			t.window[i] = static_cast<float>(0.5 - 0.5 * std::cos(phase));
		}
		unsigned bits = 0;
		while ((std::size_t{1} << bits) < kSpectrumFftSize)
			++bits;
		for (std::size_t i = 0; i < kSpectrumFftSize; ++i)
		{
			std::uint32_t reversed = 0;
			for (unsigned b = 0; b < bits; ++b)
				if (i & (std::size_t{1} << b))
					reversed |= std::uint32_t{1} << (bits - 1 - b);
			t.bitrev[i] = reversed;
		}
		return t;
	}();
	return tables;
}

// 原地复数 FFT（N 必须是 2 的幂）。re/im 各 N 个 float。
void fft_in_place(float* re, float* im, std::size_t n)
{
	const FftTables& tables = fft_tables();
	if (n != kSpectrumFftSize)
		return;
	for (std::size_t i = 0; i < n; ++i)
	{
		const std::size_t j = tables.bitrev[i];
		if (j > i)
			std::swap(re[i], re[j]);
	}
	for (std::size_t len = 2; len <= n; len <<= 1)
	{
		const double angle = -2.0 * kPi / static_cast<double>(len);
		const float wr = static_cast<float>(std::cos(angle));
		const float wi = static_cast<float>(std::sin(angle));
		const std::size_t half = len / 2;
		for (std::size_t base = 0; base < n; base += len)
		{
			float cr = 1.0f, ci = 0.0f;
			for (std::size_t k = 0; k < half; ++k)
			{
				const std::size_t a = base + k;
				const std::size_t b = a + half;
				const float vr = re[b] * cr - im[b] * ci;
				const float vi = re[b] * ci + im[b] * cr;
				const float ua = re[a], ub = im[a];
				re[a] = ua + vr;  im[a] = ub + vi;
				re[b] = ua - vr;  im[b] = ub - vi;
				const float next_r = cr * wr - ci * wi;
				ci = cr * wi + ci * wr;
				cr = next_r;
			}
		}
	}
}

} // namespace

void analyze_window(const float* mono, std::size_t frames,
                    int sample_rate, float* out, std::size_t bands)
{
	if (!out || bands == 0)
		return;
	std::fill(out, out + bands, 0.0f);
	if (sample_rate <= 0)
		return;

	constexpr std::size_t kN = kSpectrumFftSize;
	const FftTables& tables = fft_tables();
	std::array<float, kN> re{};
	std::array<float, kN> im{};
	const std::size_t use = std::min(frames, kN);
	for (std::size_t i = 0; i < use; ++i)
	{
		const float v = mono ? mono[i] : 0.0f;
		re[i] = std::isfinite(v) ? std::clamp(v, -4.0f, 4.0f) * tables.window[i] : 0.0f;
	}
	fft_in_place(re.data(), im.data(), kN);

	std::array<float, kN / 2> magnitude{};
	// Hann 窗下幅值 A 的纯音在峰值 bin 的未归一化幅度为 A*N/4。
	const float norm = 4.0f / static_cast<float>(kN);
	for (std::size_t k = 0; k < kN / 2; ++k)
		magnitude[k] = std::sqrt(re[k] * re[k] + im[k] * im[k]) * norm;

	const double nyquist = static_cast<double>(sample_rate) * 0.5;
	const double hi = std::min(static_cast<double>(kMaxFreq), nyquist * 0.98);
	const double ratio = hi / static_cast<double>(kMinFreq);
	const double bin_hz = static_cast<double>(sample_rate) / static_cast<double>(kN);
	for (std::size_t b = 0; b < bands; ++b)
	{
		const double f0 = kMinFreq * std::pow(ratio,
			static_cast<double>(b) / static_cast<double>(bands));
		const double f1 = kMinFreq * std::pow(ratio,
			static_cast<double>(b + 1) / static_cast<double>(bands));
		std::size_t lo = static_cast<std::size_t>(f0 / bin_hz);
		std::size_t end = static_cast<std::size_t>(f1 / bin_hz);
		lo = std::max<std::size_t>(lo, 1);                 // 跳过 DC
		end = std::max(end, lo + 1);
		end = std::min(end, magnitude.size());
		if (lo >= end)
			lo = std::max<std::size_t>(1, end - 1);

		double sum = 0.0;
		for (std::size_t k = lo; k < end; ++k)
			sum += static_cast<double>(magnitude[k]) * magnitude[k];
		const double rms = std::sqrt(sum / static_cast<double>(end - lo));
		const double db = 20.0 * std::log10(rms + 1e-6);
		// -80 dB .. 0 dB → 0 .. 1；静音自然落到 0。
		out[b] = static_cast<float>(std::clamp((db + 80.0) / 80.0, 0.0, 1.0));
	}
}

void SpectrumAnalyzer::reset()
{
	{
		std::lock_guard lock(mutex_);
		write_ = 0;
		count_ = 0;
	}
	pending_.clear();
	pending_ms_ = 0.0;
}

void SpectrumAnalyzer::commit(double time_ms,
	const std::array<float, kSpectrumBands>& bands)
{
	std::lock_guard lock(mutex_);
	// 交叉淡化时两路 PCM 会打同一个可听时间戳：取较响的一路，避免
	// 后写的把先写的抹掉。
	if (count_ > 0)
	{
		Frame& last = frames_[(write_ + kHistory - 1) % kHistory];
		if (std::fabs(last.time_ms - time_ms) < 0.5)
		{
			for (std::size_t i = 0; i < kSpectrumBands; ++i)
				last.bands[i] = std::max(last.bands[i], bands[i]);
			return;
		}
	}
	Frame& slot = frames_[write_];
	slot.time_ms = time_ms;
	slot.bands = bands;
	write_ = (write_ + 1) % kHistory;
	count_ = std::min(count_ + 1, kHistory);
}

void SpectrumAnalyzer::push(const float* stereo, std::size_t frames,
	double start_ms, int sample_rate)
{
	if (!stereo || frames == 0 || sample_rate <= 0)
		return;
	if (pending_.empty())
		pending_ms_ = start_ms;
	pending_.reserve(pending_.size() + frames);
	for (std::size_t i = 0; i < frames; ++i)
		pending_.push_back(0.5f * (stereo[2 * i] + stereo[2 * i + 1]));

	// 凑满一个窗就分析，然后按 hop 滑动：chunk 大小（1024 / 4096）无关。
	while (pending_.size() >= kSpectrumFftSize)
	{
		std::array<float, kSpectrumBands> bands{};
		analyze_window(pending_.data(), kSpectrumFftSize,
			sample_rate, bands.data(), kSpectrumBands);
		commit(pending_ms_, bands);
		pending_.erase(pending_.begin(),
			pending_.begin() + static_cast<std::ptrdiff_t>(kSpectrumHop));
		pending_ms_ += static_cast<double>(kSpectrumHop) * 1000.0 /
			static_cast<double>(sample_rate);
	}
}

void SpectrumAnalyzer::sample(double audible_ms, float* out,
	std::size_t bands) const
{
	if (!out || bands == 0)
		return;
	std::lock_guard lock(mutex_);
	const Frame* best = nullptr;
	for (std::size_t k = 0; k < count_; ++k)
	{
		const Frame& f = frames_[(write_ + kHistory - 1 - k) % kHistory];
		if (f.time_ms <= audible_ms)
		{
			best = &f;
			break;
		}
	}
	const std::size_t n = std::min(bands, kSpectrumBands);
	if (!best)
	{
		std::fill(out, out + bands, 0.0f);
		return;
	}
	std::copy_n(best->bands.begin(), n, out);
	std::fill(out + n, out + bands, 0.0f);
}

} // namespace music::audio
