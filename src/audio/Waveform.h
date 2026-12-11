#pragma once

#include <cstdint>
#include <filesystem>
#include <future>
#include <stop_token>
#include <string>
#include <vector>

namespace music::audio {

using Waveform = std::vector<float>;

// 在原采样率下按时间分桶，每桶保留两个声道中最大的绝对振幅。
// 空结果表示不能生成完整波形；不缓存 PCM 或写盘。
Waveform build_waveform(const std::filesystem::path& path,
	double duration_ms, std::stop_token stop = {});

// 仅由 UI 线程驱动。同一时间至多一个解码任务，任务只持有自有数据。
class WaveformPreview {
public:
	~WaveformPreview();
	void update(std::uint64_t playback_id, const std::string& path, double duration_ms);
	void cancel();
	const Waveform& peaks() const { return peaks_; }
	// 峰值数据每变化一次递增（换曲清空或后台任务完成）。宿主按需渲染时
	// 用它判断是否需要补一帧把新波形画出来。
	std::uint64_t revision() const { return revision_; }

private:
	std::uint64_t wanted_ = 0;
	bool attempted_ = false;
	Waveform peaks_;
	std::uint64_t revision_ = 0;
	std::stop_source stop_{std::nostopstate};
	std::future<Waveform> task_;
};

} // namespace music::audio
