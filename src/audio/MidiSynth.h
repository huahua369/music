#pragma once

#include "audio/MidiFile.h"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>

namespace music::audio {

// exe 目录下的 MIDI 运行时目录（default.sf3 + FluidSynth DLL + 依赖）。
// 发布形态固定为独立目录，music.exe 的导入表里不出现 MIDI DLL。
std::filesystem::path midi_runtime_dir();

// 用 LoadLibrary 加载 midi-runtime/libfluidsynth-3.dll，加载前校验
// default.sf3 的固定 SHA-256；缺失或校验失败时给出可读错误，不影响
// 其它格式（WAV/MP3/…）的播放。
class MidiRenderer {
public:
	MidiRenderer();
	~MidiRenderer();

	MidiRenderer(const MidiRenderer&) = delete;
	MidiRenderer& operator=(const MidiRenderer&) = delete;

	// 创建 synth 并加载默认音色；重复调用是空操作。
	bool open(const MidiSequence& sequence, std::string* error);
	void close();
	bool is_open() const;

	// 播放总帧数（含曲末释放尾巴）。
	std::uint64_t total_frames() const;
	// 读取交错立体声 float32。返回实际写入的帧数，0 表示结束或出错。
	std::uint64_t read(float* out, std::uint64_t frames);
	// 精确跳转：目标在前方时渲染丢弃中间帧，向后跳转重建 synth 并重放。
	bool seek(std::uint64_t frame);

private:
	struct Impl;
	std::unique_ptr<Impl> impl_;
};

} // namespace music::audio
