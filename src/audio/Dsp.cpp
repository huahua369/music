// Dsp.cpp: 十段 peaking 均衡器。系数公式来自 RBJ Audio EQ Cookbook：
// https://webaudio.github.io/Audio-EQ-Cookbook/audio-eq-cookbook.html
#include "Dsp.h"

#include <algorithm>
#include <cmath>

namespace music::audio {
namespace {

constexpr double kEqQ = 1.1;

} // namespace

void Equalizer::configure(int sample_rate, const EqSettings& settings)
{
	sample_rate_ = sample_rate;
	settings_ = settings;

	const bool any_gain = !settings.is_flat();
	active_ = settings.enabled && sample_rate > 0 && any_gain;
	preamp_ = std::pow(10.0, settings.preamp_db / 20.0);

	for (int i = 0; i < kEqBands; ++i)
	{
		Biquad& bq = bands_[static_cast<std::size_t>(i)];
		const double gain = settings.gains_db[static_cast<std::size_t>(i)];
		if (!active_ || gain == 0.0)
		{
			// 零增益段等效直通：保留 b0=1 其余为 0，process 里会整段跳过。
			bq.b0 = 1.0; bq.b1 = 0.0; bq.b2 = 0.0;
			bq.a1 = 0.0;  bq.a2 = 0.0;
			continue;
		}
		const double f0 = kEqBandFreqs[static_cast<std::size_t>(i)];
		// 频率不得超过奈奎斯特（31 Hz..16 kHz 在常规采样率下都安全，
		// 防御性截断避免极端采样率时系数发散）。
		const double freq = std::min(f0, sample_rate * 0.45);
		const double a = std::pow(10.0, gain / 40.0);
		const double w0 = 2.0 * 3.14159265358979323846 * freq / sample_rate;
		const double alpha = std::sin(w0) / (2.0 * kEqQ);
		const double cos_w0 = std::cos(w0);
		const double a0 = 1.0 + alpha / a;
		bq.b0 = (1.0 + alpha * a) / a0;
		bq.b1 = (-2.0 * cos_w0) / a0;
		bq.b2 = (1.0 - alpha * a) / a0;
		bq.a1 = (-2.0 * cos_w0) / a0;
		bq.a2 = (1.0 - alpha / a) / a0;
	}
}

void Equalizer::reset()
{
	for (auto& bq : bands_)
	{
		bq.z1[0] = bq.z1[1] = 0.0;
		bq.z2[0] = bq.z2[1] = 0.0;
	}
}

void Equalizer::process(float* data, std::uint64_t frames)
{
	if (!active_ || !data || frames == 0)
		return;

	const double pre = preamp_;
	for (std::uint64_t f = 0; f < frames; ++f)
	{
		double ch[2] = {
			static_cast<double>(data[f * 2]) * pre,
			static_cast<double>(data[f * 2 + 1]) * pre,
		};
		for (auto& bq : bands_)
		{
			// b0==1 且其余系数为 0 的段是直通段，整段跳过（常见情形：
			// 用户只动了低音两三段）。
			if (bq.b0 == 1.0 && bq.b1 == 0.0 && bq.b2 == 0.0 &&
				bq.a1 == 0.0 && bq.a2 == 0.0)
				continue;
			for (int c = 0; c < 2; ++c)
			{
				const double x = ch[c];
				const double y = bq.b0 * x + bq.z1[c];
				bq.z1[c] = bq.b1 * x - bq.a1 * y + bq.z2[c];
				bq.z2[c] = bq.b2 * x - bq.a2 * y;
				ch[c] = y;
			}
		}
		// 限幅在 -1..1（均衡器增益叠加可能超出，直接削比硬削更糟的是
		// float->设备端的未定义行为；±12dB + 前级 +12dB 最坏 +24dB 场景
		// 由 UI 侧引导用户用负前级补偿）。
		data[f * 2] = static_cast<float>(std::clamp(ch[0], -1.0, 1.0));
		data[f * 2 + 1] = static_cast<float>(std::clamp(ch[1], -1.0, 1.0));
	}
}

} // namespace music::audio
