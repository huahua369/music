#pragma once

#include "audio/MidiBackend.h"
#include "audio/MidiFile.h"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>

namespace music::audio {

// exe 目录下的 MIDI 运行时目录（default.sf3 + FluidSynth DLL + 依赖）。
// 发布形态固定为独立目录，music.exe 的导入表里不出现 MIDI DLL。
std::filesystem::path midi_runtime_dir();

// 探测 midi-runtime 是否完整可用（DLL 可加载 + default.sf3 校验通过）。
// Auto 后端用它决定走 FluidSynth 还是算法合成；探测失败只返回 false，
// 不抛异常、不影响其它格式。
bool midi_runtime_available();

// 用 LoadLibrary 加载 midi-runtime/libfluidsynth-3.dll，加载前校验
// default.sf3 的固定 SHA-256；缺失或校验失败时给出可读错误，不影响
// 其它格式（WAV/MP3/…）的播放。
class MidiRenderer final : public IMidiRenderer {
public:
	MidiRenderer();
	~MidiRenderer();

	MidiRenderer(const MidiRenderer&) = delete;
	MidiRenderer& operator=(const MidiRenderer&) = delete;

	// 创建 synth 并加载默认音色；重复调用是空操作。config.backend
	// 为 Auto/FluidSynth 时都走本后端；tuning 对音色库后端无影响。
	bool open(const MidiSequence& sequence, const MidiConfig& config,
		std::string* error) override;
	void close() override;
	bool is_open() const override;

	// 播放总帧数（含曲末释放尾巴）。
	std::uint64_t total_frames() const override;
	// 读取交错立体声 float32。返回实际写入的帧数，0 表示结束或出错。
	std::uint64_t read(float* out, std::uint64_t frames) override;
	// 精确跳转：目标在前方时渲染丢弃中间帧，向后跳转重建 synth 并重放。
	bool seek(std::uint64_t frame) override;

private:
	struct Impl;
	std::unique_ptr<Impl> impl_;
};

} // namespace music::audio
