#pragma once

#include "audio/MidiBackend.h"

#include <cstdint>
#include <memory>
#include <vector>

namespace music::audio {

// 算法合成后端：把 SMF 事件流按帧调度到自研合成器，复调、音色族映射、
// 音量/声像/延音/弯音、曲末释放与精确 seek 全部在进程内完成，不加载
// 任何外部库或音色文件。输出统一为 48 kHz 交错立体声。
class AlgoMidiRenderer final : public IMidiRenderer {
public:
	AlgoMidiRenderer();
	~AlgoMidiRenderer() override;

	AlgoMidiRenderer(const AlgoMidiRenderer&) = delete;
	AlgoMidiRenderer& operator=(const AlgoMidiRenderer&) = delete;

	bool open(const MidiSequence& sequence, const MidiConfig& config,
		std::string* error) override;
	void close() override;
	bool is_open() const override;
	std::uint64_t total_frames() const override;
	std::uint64_t read(float* out, std::uint64_t frames) override;
	bool seek(std::uint64_t frame) override;

	// 供设置页调参时热更新：只替换参数，保留已按下音的相位（下一批音生效）。
	void update_tuning(const MidiTuningSettings& tuning);

	// 诊断（测试/设置页用）：当前保留的状态快照数量，以及最近一次 seek
	// 为定位目标帧实际重新合成的帧数。快照命中时后者不超过一个快照间隔。
	std::size_t snapshot_count() const;
	std::uint64_t last_seek_replayed_frames() const;

private:
	struct Impl;
	std::unique_ptr<Impl> impl_;
};

} // namespace music::audio
