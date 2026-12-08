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

private:
	std::uint64_t wanted_ = 0;
	bool attempted_ = false;
	Waveform peaks_;
	std::stop_source stop_{std::nostopstate};
	std::future<Waveform> task_;
};

} // namespace music::audio
