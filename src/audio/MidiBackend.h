#pragma once

// MIDI 渲染后端抽象：播放器只依赖这个接口，具体后端可以是自研算法合成
// （零运行时依赖）或 FluidSynth + SF3（需要 midi-runtime 目录）。
//
// 算法合成是默认选择：零运行时依赖，发布包不携带 midi-runtime 也能播放
// MIDI。Auto 仍保留为可选：检测到完整运行时就用音色库，否则回退算法合成。

#include "audio/MidiFile.h"
#include "audio/MidiTuning.h"

#include <cstdint>
#include <memory>
#include <string>

namespace music::audio {

enum class MidiBackendKind : int {
	Auto = 0,          // 有完整运行时用音色库，否则算法合成
	Algorithm = 1,     // 纯公式合成，不依赖第三方库与音色文件
	FluidSynth = 2,    // FluidSynth 2.6.3 + default.sf3
};

const char* midi_backend_name(MidiBackendKind kind);
MidiBackendKind midi_backend_from_index(int index);

// 渲染配置。默认算法合成 + 16 族默认调音参数。
struct MidiConfig {
	MidiBackendKind backend = MidiBackendKind::Algorithm;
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

// 按配置创建后端：Auto 会探测运行时是否可用。
std::unique_ptr<IMidiRenderer> create_midi_renderer(MidiBackendKind kind);

} // namespace music::audio
