#pragma once

// 实时频谱分析：解码后的 PCM → Hann 窗 → Radix-2 FFT → 对数频段能量。
//
// 关键设计：引擎喂料比实际听感超前约 1.5 秒（SDL 流缓冲），所以每帧
// 频谱都带「这段 PCM 在曲目里的时间」标签；UI 读取时按当前可听位置
// sample()，取时间不晚于可听位置的最新一帧，频谱才不会抢在鼓点前面。
// 帧历史用 mutex 保护（worker 写、UI 每帧读），pending 缓冲由 worker
// 独占，避免每帧都抢锁。

#include <array>
#include <cstddef>
#include <mutex>
#include <vector>

namespace music::audio {

constexpr std::size_t kSpectrumBands   = 64;
constexpr std::size_t kSpectrumFftSize = 2048;
constexpr std::size_t kSpectrumHop     = 1024;   // 50% 重叠

// 对单声道 PCM 的前 kSpectrumFftSize 帧（不足补零）做 Hann + FFT，
// 把幅度谱按 30 Hz ~ min(18 kHz, Nyquist) 的对数刻度分到 bands 个频段，
// 输出归一化到 0..1 的 dB 能量。out 必须有 bands 个 float。
void analyze_window(const float* mono, std::size_t frames,
                    int sample_rate, float* out, std::size_t bands);

class SpectrumAnalyzer {
public:
	// 换曲 / seek / 停止时清空：旧时间轴的帧不能混进新曲目。
	void reset();

	// worker 线程：追加一段（EQ 之后的）交错立体声 PCM。start_ms 是这段
	// 数据的第一帧在曲目中的时间（毫秒）。累积够一个窗就分析并推进 hop。
	void push(const float* stereo, std::size_t frames,
	          double start_ms, int sample_rate);

	// UI 线程：取可听时间 audible_ms 对应的最新一帧。没有合适帧输出 0。
	void sample(double audible_ms, float* out, std::size_t bands) const;

private:
	struct Frame {
		double time_ms = -1.0;
		std::array<float, kSpectrumBands> bands{};
	};
	static constexpr std::size_t kHistory = 160;   // ≈ 3.4 秒 @ 21ms 步进

	mutable std::mutex mutex_;
	std::array<Frame, kHistory> frames_{};
	std::size_t write_ = 0;
	std::size_t count_ = 0;

	// 仅 worker 访问：等待凑满一个 FFT 窗的单声道样本与其起始时间。
	std::vector<float> pending_;
	double pending_ms_ = 0.0;

	void commit(double time_ms, const std::array<float, kSpectrumBands>& bands);
};

} // namespace music::audio
