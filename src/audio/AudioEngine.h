#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace music::audio {

struct EqSettings;
struct MidiConfig;

enum class PlayerState {
	Stopped,
	Loading,
	Playing,
	Paused,
	Ended,
	Error,
};

const char* to_string(PlayerState state);

// 当前可用的物理播放设备（系统默认不在其中，由 UI 侧以 DEFAULT 伪项表示）。
struct OutputDeviceInfo {
	unsigned int id = 0;
	std::string name;
};
std::vector<OutputDeviceInfo> enumerate_playback_devices();
inline constexpr unsigned int kDefaultOutputDevice = 0xFFFFFFFFu;

struct Snapshot {
	PlayerState state = PlayerState::Stopped;
	double position_ms = 0.0;
	double duration_ms = 0.0;
	float volume = 0.8f;
	std::string title;
	std::string error;
	// 交叉淡化自动切歌计数：每次「淡入的下一首转正」+1。UI 对比自己
	// 记住的序号即可感知引擎已无缝切到下一首（不走 Ended 状态）。
	std::uint64_t advance_seq = 0;
	// 自动转正所消费的队列项编号，与路径无关。
	std::uint64_t advance_target_id = 0;
	// 每次打开或重新开始一首曲目分配新编号，与播放状态一起读取。
	std::uint64_t playback_id = 0;
	// 引擎当前实际播放的文件（UTF-8 路径）：自然播放时与 UI 传入的
	// 一致；交叉淡化转正后是引擎自行淡入的那首，UI 据此对齐队列。
	std::string advance_path;
	// PCM 缓存已解码区间（归一化 0..1），供进度条绘制解码进度；
	// 非缓存格式为空。seek 后第一个区间即播放头后方。
	std::vector<std::pair<double, double>> decoded_ranges;
};

// 后台解码 + SDL3 输出。所有命令线程安全，UI 每帧读取 snapshot()。
class AudioEngine {
public:
	struct PlayRequest {
		std::uint64_t playback_id = 0;
		std::uint64_t advance_seq = 0;
	};

	AudioEngine();
	~AudioEngine();

	AudioEngine(const AudioEngine&) = delete;
	AudioEngine& operator=(const AudioEngine&) = delete;

	bool initialize();
	void shutdown();

	// 显式播放作废旧预读。若按旧自动切歌序号提交，返回 0 playback_id。
	PlayRequest play_file(std::string path,
		std::optional<std::uint64_t> expected_advance = std::nullopt);
	void pause();
	void resume();
	void toggle_pause();
	void stop();
	bool seek(double position_ms, std::uint64_t playback_id);
	void set_volume(float volume);
	// 设备热插拔（M6）：输出设备被移除后重建设备与流，尽量保持当前
	// 曲目与位置。线程安全（内部经 worker 线程执行重建）。
	void recover_device();
	// ReplayGain（P1）：当前曲目的增益（dB，来自 RG 标签）；worker 在
	// EQ 之后按系数缩放。交叉淡化的淡入流经 set_next_file 单独设置，
	// 转正时无缝接管。
	void set_track_gain(float gain_db);
	// 当前输出设备 id（热插拔比对用；0 = 未打开）。
	unsigned int output_device() const;
	// 输出设备切换：记录期望设备（0xFFFFFFFF = 系统默认）并请求 worker 按
	// 热插拔同一路径重建输出（保持当前曲目与位置）；未初始化时只记录，
	// initialize() 会直接打开期望的设备。打开失败时回退系统默认。
	void set_output_device(unsigned int device_id);
	unsigned int desired_output_device() const;
	// 播放速度（SDL 流频率比：变速且音调随之变化）。
	// 范围钳制 0.5–2.0，线程安全；worker 在下一次循环把比率下发到主/淡入流，
	// 换曲与热插拔重建时同样生效。位置计数按输入帧，不受速度影响。
	void set_speed(double speed);
	double speed() const;

	// 均衡器设置（十段 peaking + 前级增益）。线程安全；参数变更会丢弃
	// 音频流里用旧系数处理过的积压数据，从当前听感位置即时重填，避免
	// 等待约 1.5 秒缓冲排空才有听感变化。
	void set_equalizer(const EqSettings& settings);

	// MIDI 渲染后端与调音参数。线程安全；作用于其后 prepare 的 MIDI 曲目
	// （当前已打开、正在播放的曲目不受影响，切歌/重置后生效）。
	void set_midi_config(const MidiConfig& settings);

	// 交叉淡化设置：开启后，当前曲目临近结尾时把 set_next_file 指定的
	// 下一首提前淡入（双流混音，两首采样率不同也可用），淡出完成后
	// 无缝转正并递增 snapshot 的 advance_seq。
	void set_crossfade(bool enabled, double seconds);
	// 设置交叉淡化/无缝拼接目标与对应增益。传空串清除；已转正且 UI
	// 尚未同步时拒绝这条过时指令。
	bool set_next_file(std::string path, std::uint64_t expected_advance,
		float gain_db = 0.0f, std::uint64_t target_id = 0);

	Snapshot snapshot() const;
	std::string last_error() const;

	// 读取与「当前可听位置」对齐的频谱能量（0..1，共 n 个频段）。
	// 引擎喂料比听感超前约 1.5 秒，内部按可听时间取帧，频谱不会抢拍。
	// 非 Playing 状态输出全 0；UI 侧自行做平滑与峰值保持。
	void read_spectrum(float* out, std::size_t n) const;

private:
	struct Impl;
	std::unique_ptr<Impl> impl_;
};

} // namespace music::audio
