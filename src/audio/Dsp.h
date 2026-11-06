#pragma once

#include <array>
#include <cstdint>

namespace music::audio {

// 十段图示均衡器的中心频率（Hz）。Q 固定 1.1，各段之间在 -3dB 交叠处
// 大致衔接，不做增益补偿曲线拟合。
inline constexpr int kEqBands = 10;
inline constexpr std::array<double, kEqBands> kEqBandFreqs = {
	31.0, 62.0, 125.0, 250.0, 500.0, 1000.0, 2000.0, 4000.0, 8000.0, 16000.0,
};

struct EqSettings {
	bool enabled = false;
	double preamp_db = 0.0;                      // 总增益，先于各段滤波
	std::array<double, kEqBands> gains_db{};      // 各段 ±12 dB

	bool is_flat() const
	{
		if (preamp_db != 0.0)
			return false;
		for (double g : gains_db)
			if (g != 0.0)
				return false;
		return true;
	}
};

// 不可变频的 peaking 双二阶节（RBJ Audio EQ Cookbook 公式），转置直接
// 形式 II 实现以减小浮点截断噪声。线程模型：只允许一个线程调用
// configure/process/reset（AudioEngine 的解码线程），设置由外部加锁拷入。
class Equalizer {
public:
	// 重算全部系数。sample_rate 变化时必须调用；增益变化时也调用（保留
	// 滤波状态以避免切换瞬间的咔嗒声）。
	void configure(int sample_rate, const EqSettings& settings);

	// 就地处理交错立体声 float（每帧两个 float）。非激活状态直接返回。
	void process(float* data, std::uint64_t frames);

	// 清滤波状态（换曲/seek 后调用，丢弃旧位置的余响）。
	void reset();

	bool active() const { return active_; }
	int sample_rate() const { return sample_rate_; }

private:
	struct Biquad {
		// 归一化系数（a0 已除入其余项）
		double b0 = 1.0, b1 = 0.0, b2 = 0.0;
		double a1 = 0.0, a2 = 0.0;
		// 转置直接形式 II 的两个延迟状态 × 左右声道
		double z1[2] = {0.0, 0.0};
		double z2[2] = {0.0, 0.0};
	};
	std::array<Biquad, kEqBands> bands_;
	EqSettings settings_;
	int sample_rate_ = 0;
	bool active_ = false;
	double preamp_ = 1.0;
};

} // namespace music::audio
