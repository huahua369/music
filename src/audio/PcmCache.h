#pragma once

// 整曲 PCM 缓存：源音频（FLAC / MP3 / MIDI）首次播放时在后台全速解码，
// 写入内存映射的临时文件；播放线程从映射区读取，seek 退化为改游标。
// 单曲槽位：同一时刻磁盘上只保留当前曲目一份缓存（crossfade 期间短暂两份，
// 旧曲 close 后立即删除）；退出程序保留当前缓存，重开同一曲目直接命中。

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace music::audio {

struct MidiConfig;

class PcmCache {
public:
	// 每 Decoder 一份的读取游标；底层的映射文件与解码线程可被多个游标共享。
	struct State {
		struct Impl;
		std::unique_ptr<Impl> impl;

		State();
		~State();
		State(State&&) noexcept;
		State& operator=(State&&) noexcept;

		// 读取交错立体声 float32；数据未解码到位时等待后台线程（边解码边播）。
		std::uint64_t read(float* out, std::uint64_t frames);
		// 仅移动游标，O(1)；不等待解码。后台仍在解码时，把播放头
		// 位置作为优先区间交给 worker：先解码 [frame, total)，再回头
		// 补 [0, frame)，让长曲跳转后尽快出声。
		bool seek(std::uint64_t frame);
		std::uint64_t total() const;
		bool valid() const;
		// 已解码的帧区间（已合并、有序），供进度条绘制解码进度。
		std::vector<std::pair<std::uint64_t, std::uint64_t>> decoded_ranges() const;
	};

	// 尝试打开或创建缓存。任何失败返回 impl 为空的 State，调用方按原流式
	// 解码路径播放——缓存不得成为播放阻塞点。
	static State open(
		const std::filesystem::path& source,
		std::uint64_t source_size,
		std::uint64_t source_mtime,
		int sample_rate,
		std::uint64_t total_frames,
		bool midi,
		const MidiConfig* midi_config,
		std::string* error);

	// 缓存目录（与 playback.json 同策略：便携模式在 exe/data，否则用户目录）。
	static std::filesystem::path directory();

	// 在进程仍在正常运行时释放所有映射、等待 worker 退出。避免把
	// CacheFile 的析构留给全局静态析构阶段（CRT/SDL 已开始收尾时
	// 再 join 线程、close 映射容易触发堆损坏）。不删除缓存文件。
	static void shutdown();
};

} // namespace music::audio
