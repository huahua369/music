#pragma once

// MIDI 渲染后端：播放器固定使用自研算法合成，不加载任何第三方 MIDI 库、
// 动态链接库或音色文件。零运行时依赖，发布包不需要附随 MIDI 资产。

#include "audio/MidiFile.h"
#include "audio/MidiTuning.h"

#include <cstdint>
#include <memory>
#include <string>

namespace music::audio {

// 渲染配置。默认 16 族调音参数；MIDI 播放始终走算法合成。
struct MidiConfig {
	MidiTuningSettings tuning{};

	MidiConfig() { tuning = make_default_tuning(); }
};

MidiConfig make_default_midi_config();

// 所有后端共用的最小接口，与现有 MidiRenderer 的方法一一对应。
class IMidiRenderer {
public:
	virtual ~IMidiRenderer() = default;

	virtual bool open(const MidiSequence& sequence, const MidiConfig& config,
		std::string* error) = 0;
	virtual void close() = 0;
	virtual bool is_open() const = 0;
	// 播放总帧数（含曲末释放尾巴）。
	virtual std::uint64_t total_frames() const = 0;
	// 读取交错立体声 float32；返回实际帧数，0 表示结束或出错。
	virtual std::uint64_t read(float* out, std::uint64_t frames) = 0;
	// 精确跳转；失败返回 false（调用方会停下报错，不会无声续放）。
	virtual bool seek(std::uint64_t frame) = 0;
};

// 创建算法合成渲染器；配置中的 tuning 在 open 时生效。
std::unique_ptr<IMidiRenderer> create_midi_renderer();

} // namespace music::audio
