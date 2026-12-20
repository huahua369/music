#pragma once

#include <cstdint>
#include <filesystem>
#include <stop_token>
#include <string>
#include <utility>
#include <vector>

#include "audio/MidiBackend.h"
#include "audio/PcmCache.h"

namespace music::audio {

// 统一解码接口：无论源格式如何，都向播放层输出 float32 立体声交错帧。
// 源采样率与声道数通过查询接口获得，由调用方决定重采样策略。
class Decoder {
public:
	Decoder();
	~Decoder();

	Decoder(const Decoder&) = delete;
	Decoder& operator=(const Decoder&) = delete;
	Decoder(Decoder&& other) noexcept;
	Decoder& operator=(Decoder&& other) noexcept;

	bool open(const std::filesystem::path& path, std::string* error = nullptr);
	// 波形使用正在播放的、已知时长的副本，避免重复扫描 MP3 帧数。
	bool open_for_waveform(const std::filesystem::path& path, double duration_ms, std::stop_token stop);
	// MIDI 的 open() 只解析 SMF（曲库扫描可以廉价拿到时长），prepare() 才
	// 创建算法渲染器；其它格式为空操作。播放前必须先 prepare，否则
	// read_stereo 只会返回 0。调音参数由 set_midi_config 指定，不设置时默认音色。
	void set_midi_config(const MidiConfig& config) { midi_config_ = config; }
	// 后台缓存解码器/波形副本用：关闭自身缓存，避免递归建缓存。
	void set_pcm_cache_enabled(bool enabled) { pcm_cache_enabled_ = enabled; }
	bool prepare(std::string* error = nullptr);
	void close();
	bool is_open() const { return kind_ != Kind::None; }
	// 当前是否命中/建立 PCM 缓存（诊断用）。
	bool using_pcm_cache() const { return pcm_cache_.valid(); }
	// PCM 缓存已解码区间，归一化到 0..1；非缓存格式返回空。
	std::vector<std::pair<double, double>> pcm_decode_ranges() const;

	int sample_rate() const { return sample_rate_; }
	int channels() const { return channels_; }
	std::uint64_t total_frames() const { return total_frames_; }
	// 真 gapless：MP3 LAME 标签的编码延迟/填充（帧数，其它格式为 0）。
	// total_frames() 已扣除这两段——引擎帧域即「真实音频」域。
	std::uint64_t start_trim() const { return start_trim_; }
	std::uint64_t end_trim() const { return end_trim_; }
	double duration_ms() const;

	// 读取并转换为双声道交错 float32。返回实际读取的帧数，0 表示结束或出错。
	std::uint64_t read_stereo(float* out, std::uint64_t frames);
	bool seek(std::uint64_t frame);

private:
	enum class Kind { None, Wav, Mp3, Flac, Ogg, Opus, MediaFoundation, Midi };
	bool open_impl(const std::filesystem::path& path, std::string* error, double preview_ms, std::stop_token stop);

	// .ogg / .oga 里既可能装 Vorbis 也可能装 Opus，分开尝试。
	bool open_vorbis(const std::filesystem::path& path, std::string* error);
	bool open_opus(const std::filesystem::path& path, std::string* error, bool preview, std::stop_token stop);
	// M4A/AAC 等容器走 Windows Media Foundation（系统自带解码，无额外二进制）。
	bool open_mf(const std::filesystem::path& path, std::string* error);

	Kind kind_ = Kind::None;
	void* file_ = nullptr;
	int sample_rate_ = 0;
	int channels_ = 0;
	std::uint64_t total_frames_ = 0;
	// MP3 裁剪状态：start=编码延迟（读时丢弃）、end=编码填充（读满即止）、
	// raw/total_raw = 含两段的原始帧域（seek 换算用）。
	std::uint64_t start_trim_ = 0;
	std::uint64_t end_trim_ = 0;
	std::uint64_t total_raw_ = 0;
	std::uint64_t raw_pos_ = 0;
	std::uint64_t trim_skip_ = 0;
	std::vector<float> scratch_;
	MidiConfig midi_config_;
	PcmCache::State pcm_cache_;
	bool pcm_cache_enabled_ = true;
	// 缓存 key 的源身份：open_impl 时记录，prepare 时交给缓存层。
	std::filesystem::path source_path_;
};

} // namespace music::audio
