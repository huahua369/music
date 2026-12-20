// AudioEngine.cpp: 后台解码线程 + SDL3 音频流输出。
#include "AudioEngine.h"

#include "Decoder.h"
#include "Dsp.h"
#include "MidiBackend.h"
#include "Spectrum.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <mutex>
#include <thread>
#include <vector>

namespace music::audio {
namespace {

constexpr std::uint64_t kChunkFrames = 4096;
constexpr std::uint64_t kBytesPerStereoFrame = 2 * sizeof(float);
constexpr double kBufferSeconds = 1.5;

std::filesystem::path path_from_utf8(const std::string& text)
{
	return std::filesystem::path(
		std::u8string(reinterpret_cast<const char8_t*>(text.data()), text.size()));
}

std::string display_name(const std::string& path)
{
	const std::size_t slash = path.find_last_of("/\\");
	std::string name = slash == std::string::npos ? path : path.substr(slash + 1);
	const std::size_t dot = name.find_last_of('.');
	if (dot != std::string::npos && dot > 0)
		name.resize(dot);
	return name;
}

} // namespace

const char* to_string(PlayerState state)
{
	switch (state)
	{
	case PlayerState::Stopped: return "stopped";
	case PlayerState::Loading: return "loading";
	case PlayerState::Playing: return "playing";
	case PlayerState::Paused: return "paused";
	case PlayerState::Ended: return "ended";
	case PlayerState::Error: return "error";
	}
	return "unknown";
}

struct AudioEngine::Impl {
	mutable std::mutex mutex;
	std::condition_variable cv;
	std::thread worker;
	bool quit = false;
	bool initialized = false;
	bool owns_audio = false;

	SDL_AudioStream* stream = nullptr;
	// 逻辑音频设备：显式 SDL_OpenAudioDevice 打开（不能用
	// SDL_OpenAudioDeviceStream——它禁止再绑第二条流，交叉淡化需要
	// 把淡入流绑到同一设备做混音）。shutdown 时 SDL_CloseAudioDevice。
	SDL_AudioDeviceID device = 0;
	SDL_AudioDeviceID desired_device = SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK;

	// 命令（受 mutex 保护）
	bool play_requested = false;
	std::string play_path;
	std::uint64_t requested_playback_id = 0;
	bool stop_requested = false;
	bool pause_requested = false;
	bool restart_requested = false;
	bool device_recover_requested = false;   // 设备热插拔恢复（worker 执行）
	double seek_request_ms = -1.0;
	// ReplayGain：当前曲目增益系数（EQ 后缩放）与淡入流系数（转正接管）。
	float track_gain_db = 0.0f;
	float track_gain_factor = 1.0f;
	float next_gain_db = 0.0f;
	float next_gain_factor = 1.0f;
	float volume = 0.8f;
	EqSettings eq_next;              // 新的均衡器设置，worker 应用后清脏标记
	bool eq_dirty = false;
	// EQ 即时生效：参数变化时请求丢弃旧缓冲并从听感位置重填。区别于
	// eq_dirty（仅重算系数）：这里要动流与解码位置，必须在 worker 内做。
	bool eq_flush_requested = false;
	double speed = 1.0;               // 播放速度（频率比），worker 下发到各流
	bool speed_dirty = false;
	MidiConfig midi_config;          // MIDI 调音；worker 在 prepare 前读取

	// 快照（受 mutex 保护）
	PlayerState state = PlayerState::Stopped;
	double position_ms = 0.0;
	double duration_ms = 0.0;
	std::string title;
	std::string error;
	// 当前正在播放的文件（UTF-8 路径）；交叉淡化转正后即下一首的路径，
	// UI 据此把播放队列对齐到引擎实际播放的曲目。
	std::string active_path;
	// 交叉淡化自动切歌计数（snapshot 可见）。
	std::uint64_t advance_seq = 0;
	std::uint64_t advance_target_id = 0;
	std::uint64_t playback_id = 0;
	std::uint64_t last_playback_id = 0;

	// 交叉淡化命令（受 mutex 保护）
	bool crossfade_enabled = false;
	double crossfade_seconds = 4.0;
	std::string next_path;              // UI 指定的下一首；空 = 无
	std::uint64_t next_target_id = 0;

	// 仅解码线程访问
	Decoder decoder;
	int sample_rate = 0;
	std::uint64_t fed_frames = 0;
	double seek_base_ms = 0.0;
	bool eof = false;
	// 均衡器：解码后、入 SDL 流之前处理。增益变化时重算系数但保留滤波
	// 状态（平滑过渡），换曲/seek 时 reset。
	Equalizer eq;
	// 到结尾后等待设备放完尾部缓冲：记录上次剩余帧数，用来区分「还在放」
	// 和「设备卡住」；只有明显停滞才兜底判定 Ended。
	std::uint64_t eof_last_queued = 0;
	int eof_stalls = 0;
	std::vector<float> stereo;
	// 频谱分析：worker 在 EQ 之后喂 PCM（带曲目内时间戳），UI 按可听
	// 位置读取，避免 1.5 秒喂料缓冲让频谱抢在鼓点前面。
	SpectrumAnalyzer spectrum;

	// ---- 交叉淡化（worker 线程内部状态）----
	// 喂料流：当前曲目写入的流。绝大多数时候就是设备宿主流 stream；
	// 一次淡化转正后指向原来的淡入流。宿主流由手动 SDL_CreateAudioStream
	// 创建（设备热插拔恢复时会随设备一起销毁重建，见 recover_output_locked）。
	SDL_AudioStream* active = nullptr;
	// 淡入流：淡化开始时创建、绑到同一设备（SDL 自动混音 + 重采样，
	// 两首采样率不同也能淡），转正后成为 active。
	SDL_AudioStream* fade_stream = nullptr;
	Decoder next_decoder;
	int next_rate = 0;
	double next_duration_ms = 0.0;
	std::string next_title;
	std::string next_promote_path;      // 淡化目标路径（转正时写入 active_path）
	std::uint64_t next_fed_frames = 0;
	bool fading = false;
	double fade_total_ms = 0.0;
	Equalizer eq_fade;                  // 淡入声道独立滤波，避免两路互相污染状态
	std::vector<float> stereo_next;

	void run();
	void clear_track();
	void apply_seek(double target_ms);
	// EQ 参数变更后丢弃旧系数处理的缓冲，从当前听感位置重填，使新参数即时可闻。
	void apply_eq_flush();
	void recover_output_locked();   // 设备重建（worker 锁内调用）
	SDL_AudioDeviceID open_with_fallback(SDL_AudioDeviceID desired, const SDL_AudioSpec& spec);
	void update_position();
	std::uint64_t queued_frames() const;
	std::int64_t target_bytes() const;
	void cancel_fade();
	void reset_feeding();
	void fade_step(std::unique_lock<std::mutex>& lock);
	void promote_fade();
};

std::uint64_t AudioEngine::Impl::queued_frames() const
{
	if (!active)
		return 0;
	const int queued = SDL_GetAudioStreamQueued(active);
	if (queued <= 0)
		return 0;
	return static_cast<std::uint64_t>(queued) / kBytesPerStereoFrame;
}

std::int64_t AudioEngine::Impl::target_bytes() const
{
	if (sample_rate <= 0)
		return 0;
	return static_cast<std::int64_t>(
		static_cast<double>(sample_rate) * static_cast<double>(kBytesPerStereoFrame) *
		kBufferSeconds);
}

void AudioEngine::Impl::update_position()
{
	if (!decoder.is_open() || sample_rate <= 0)
		return;

	const std::uint64_t queued = queued_frames();
	const std::uint64_t played = fed_frames > queued ? fed_frames - queued : 0;
	double position = seek_base_ms +
		static_cast<double>(played) * 1000.0 / static_cast<double>(sample_rate);
	if (duration_ms > 0.0 && position > duration_ms)
		position = duration_ms;
	if (position < 0.0)
		position = 0.0;
	position_ms = position;
}

void AudioEngine::Impl::clear_track()
{
	reset_feeding();
	decoder.close();
	sample_rate = 0;
	fed_frames = 0;
	seek_base_ms = 0.0;
	eof = false;
	eof_last_queued = 0;
	eof_stalls = 0;
	position_ms = 0.0;
	duration_ms = 0.0;
	title.clear();
	active_path.clear();
	error.clear();
	state = PlayerState::Stopped;
	spectrum.reset();
}

// 放弃进行中的淡化：销毁淡入流与下一首解码器，恢复当前流增益。
void AudioEngine::Impl::cancel_fade()
{
	if (fade_stream)
	{
		SDL_UnbindAudioStream(fade_stream);
		SDL_DestroyAudioStream(fade_stream);
		fade_stream = nullptr;
	}
	next_decoder.close();
	next_rate = 0;
	next_duration_ms = 0.0;
	next_title.clear();
	next_promote_path.clear();
	next_fed_frames = 0;
	eq_fade = Equalizer{};
	if (fading && active)
		SDL_SetAudioStreamGain(active, volume);   // 淡出中途放弃：增益复位
	fading = false;
}

// 停掉淡化并把喂料流归位到设备宿主流（开始播新曲目时用；宿主流的
// 输入格式随后会按新曲目重设）。
void AudioEngine::Impl::reset_feeding()
{
	cancel_fade();
	if (active && active != stream)
	{
		SDL_UnbindAudioStream(active);
		SDL_DestroyAudioStream(active);
	}
	active = stream;
	if (stream)
	{
		SDL_ClearAudioStream(stream);
		SDL_SetAudioStreamGain(stream, volume);
	}
}

void AudioEngine::Impl::apply_seek(double target_ms)
{
	if (!decoder.is_open() || sample_rate <= 0)
		return;

	// 淡化进行中 seek：视为用户对当前曲的干预，放弃这次淡化。
	cancel_fade();
	// 时间轴变了，旧帧与 pending 样本都不能留。
	spectrum.reset();

	if (target_ms < 0.0)
		target_ms = 0.0;
	if (duration_ms > 0.0 && target_ms > duration_ms)
		target_ms = duration_ms;

	std::uint64_t frame = static_cast<std::uint64_t>(
		target_ms * static_cast<double>(sample_rate) / 1000.0 + 0.5);
	const std::uint64_t total = decoder.total_frames();
	if (total > 0 && frame > total)
		frame = total;

	if (stream)
		SDL_ClearAudioStream(stream);
	if (active && active != stream)
		SDL_ClearAudioStream(active);
	if (!decoder.seek(frame))
	{
		error = "跳转失败";
		state = PlayerState::Error;
		SDL_PauseAudioStreamDevice(stream);
		return;
	}

	fed_frames = 0;
	seek_base_ms = static_cast<double>(frame) * 1000.0 / static_cast<double>(sample_rate);
	eof = false;
	eof_last_queued = 0;
	eof_stalls = 0;
	eq.reset();
	if (state == PlayerState::Ended)
	{
		state = PlayerState::Paused;
		playback_id = ++last_playback_id;
		SDL_PauseAudioStreamDevice(stream);
	}
	position_ms = seek_base_ms;
	update_position();
}

// EQ 参数变更后立即生效：SDL 流里已积压约 kBufferSeconds 秒用旧系数处理
// 的音频，只重算系数要等这段排空才听得见（实测约 1 秒）。这里在 worker
// 锁内丢弃积压、把解码器退回"用户此刻听到的位置"，用新系数重新喂入。
// 时间轴语义与 apply_seek 一致：seek_base_ms 视作新起点，fed_frames 归零。
void AudioEngine::Impl::apply_eq_flush()
{
	if (!decoder.is_open() || sample_rate <= 0 || !active)
		return;

	// 正在交叉淡化时两条流各有独立 EQ，淡化是短时过程，等淡化结束系数
	// 自然生效即可；此刻强行改时间轴会打乱两路对齐。
	if (fading || (active && active != stream))
		return;

	// 用户实际听到的帧号 = 已喂入 - 还在流里没播的。
	const std::uint64_t queued = queued_frames();
	const std::uint64_t heard = fed_frames > queued ? fed_frames - queued : 0;
	const std::uint64_t base_frame = static_cast<std::uint64_t>(
		seek_base_ms * static_cast<double>(sample_rate) / 1000.0 + 0.5);
	const std::uint64_t resume = base_frame + heard;

	SDL_ClearAudioStream(stream);

	if (!decoder.seek(resume))
	{
		// seek 失败就不要动时间轴，否则位置会跳；系数仍会在后续块生效。
		eq.configure(sample_rate, eq_next);
		eq_dirty = false;
		update_position();
		return;
	}

	fed_frames = 0;
	seek_base_ms = static_cast<double>(resume) * 1000.0 / static_cast<double>(sample_rate);
	eof = false;
	eof_last_queued = 0;
	eof_stalls = 0;
	eq.configure(sample_rate, eq_next);
	eq.reset();
	spectrum.reset();
	eq_dirty = false;
	update_position();
}

// 按期望设备打开，失败则回退系统默认（并把期望改成默认，避免下次仍撞同一失败）。
SDL_AudioDeviceID AudioEngine::Impl::open_with_fallback(SDL_AudioDeviceID desired, const SDL_AudioSpec& spec)
{
	SDL_AudioDeviceID opened = SDL_OpenAudioDevice(desired, &spec);
	if (opened != 0)
		return opened;
	if (desired != SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK)
	{
		opened = SDL_OpenAudioDevice(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec);
		if (opened != 0)
			desired_device = SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK;
	}
	return opened;
}

// 输出设备被移除后的恢复（worker 锁内调用）：重建逻辑设备与主流，
// 保持当前曲目与位置——解码器读的是文件，与设备无关，按需 seek 即可。
void AudioEngine::Impl::recover_output_locked()
{
	const bool was_playing = state == PlayerState::Playing
		|| state == PlayerState::Loading;
	const double pos = position_ms;

	cancel_fade();
	if (active && active != stream)
	{
		SDL_UnbindAudioStream(active);
		SDL_DestroyAudioStream(active);
	}
	active = nullptr;
	if (stream)
	{
		SDL_UnbindAudioStream(stream);
		SDL_DestroyAudioStream(stream);
		stream = nullptr;
	}
	if (device)
	{
		SDL_CloseAudioDevice(device);
		device = 0;
	}

	SDL_AudioSpec spec = {};
	spec.format = SDL_AUDIO_F32;
	spec.channels = 2;
	spec.freq = 48000;
	device = open_with_fallback(desired_device, spec);
	if (device == 0)
	{
		state = PlayerState::Error;
		error = std::string("音频设备恢复失败: ") + SDL_GetError();
		return;
	}
	stream = SDL_CreateAudioStream(&spec, &spec);
	if (!stream || !SDL_BindAudioStream(device, stream))
	{
		const std::string reason = stream
			? std::string("绑定音频流失败: ") + SDL_GetError()
			: std::string("创建音频流失败: ") + SDL_GetError();
		if (stream)
		{
			SDL_DestroyAudioStream(stream);
			stream = nullptr;
		}
		SDL_CloseAudioDevice(device);
		device = 0;
		state = PlayerState::Error;
		error = reason;
		return;
	}
	SDL_SetAudioStreamGain(stream, volume);
	SDL_SetAudioStreamFrequencyRatio(stream, static_cast<float>(speed));
	active = stream;
	eof = false;
	eof_last_queued = 0;
	eof_stalls = 0;
	spectrum.reset();

	if (!play_path.empty() && decoder.is_open())
	{
		// 回到原位置继续（或保持暂停）。
		apply_seek(pos);
		state = was_playing ? PlayerState::Playing : PlayerState::Paused;
		if (was_playing)
		{
			fed_frames = static_cast<std::uint64_t>(
				pos * static_cast<double>(sample_rate) / 1000.0 + 0.5);
		}
		else
		{
			SDL_PauseAudioStreamDevice(stream);
		}
		position_ms = pos;
		update_position();
	}
	else
	{
		state = PlayerState::Stopped;
	}
}

// 淡化推进：两路补水 + 按可听位置推进增益斜坡 + 完成判定。
void AudioEngine::Impl::fade_step(std::unique_lock<std::mutex>& lock)
{
	constexpr std::uint64_t kFadeChunkFrames = 1024;   // ~21ms，增益台阶更细
	bool did_work = false;

	// 旧曲：还没喂完就继续补（小块，让淡出斜坡跟得上）。
	if (!eof && active &&
		static_cast<std::int64_t>(queued_frames() * kBytesPerStereoFrame) <
			target_bytes())
	{
		const std::uint64_t got =
			decoder.read_stereo(stereo.data(), kFadeChunkFrames);
		if (got == 0)
			eof = true;
		else
		{
			if (eq_dirty)
			{
				eq.configure(sample_rate, eq_next);
				if (next_rate > 0)
					eq_fade.configure(next_rate, eq_next);
				eq_dirty = false;
			}
			eq.process(stereo.data(), got);
		if (track_gain_factor != 1.0f)
		{
			const std::size_t n = static_cast<std::size_t>(got) * 2;
			for (std::size_t i = 0; i < n; ++i)
				stereo[i] *= track_gain_factor;
		}
			// 淡化期间以旧曲为主分析：淡入流的时间轴与旧曲不共线，
			// 混进去会让频谱在切歌瞬间跳变。
			spectrum.push(stereo.data(), got,
				seek_base_ms + static_cast<double>(fed_frames) * 1000.0 /
					static_cast<double>(sample_rate), sample_rate);
			SDL_PutAudioStreamData(active, stereo.data(),
				static_cast<int>(got * kBytesPerStereoFrame));
			fed_frames += got;
			did_work = true;
		}
	}

	// 新曲：往淡入流里补水。
	if (fade_stream && next_decoder.is_open())
	{
		const std::int64_t fade_target = next_rate > 0
			? static_cast<std::int64_t>(static_cast<double>(next_rate) *
				static_cast<double>(kBytesPerStereoFrame) * kBufferSeconds)
			: 0;
		const int fade_queued_bytes = SDL_GetAudioStreamQueued(fade_stream);
		if (static_cast<std::int64_t>(fade_queued_bytes) < fade_target)
		{
			const std::uint64_t got = next_decoder.read_stereo(
				stereo_next.data(), kFadeChunkFrames);
			if (got > 0)
			{
				eq_fade.process(stereo_next.data(), got);
				if (next_gain_factor != 1.0f)
				{
					const std::size_t n = static_cast<std::size_t>(got) * 2;
					for (std::size_t i = 0; i < n; ++i)
						stereo_next[i] *= next_gain_factor;
				}
				SDL_PutAudioStreamData(fade_stream, stereo_next.data(),
					static_cast<int>(got * kBytesPerStereoFrame));
				next_fed_frames += got;
				did_work = true;
			}
		}
	}

	update_position();

	// 斜坡按「可听位置」推进：流增益在设备取数时才生效，已喂进缓冲的
	// 帧并不携带增益，所以用 fed-queued 计算进度，否则斜坡会超前。
	double progress = 0.0;
	if (fade_stream && next_rate > 0 && fade_total_ms > 0.0)
	{
		const int fq = SDL_GetAudioStreamQueued(fade_stream);
		const std::uint64_t fade_queued = fq > 0
			? static_cast<std::uint64_t>(fq) / kBytesPerStereoFrame : 0;
		const std::uint64_t played = next_fed_frames > fade_queued
			? next_fed_frames - fade_queued : 0;
		progress = static_cast<double>(played) * 1000.0 /
			static_cast<double>(next_rate) / fade_total_ms;
	}

	// 旧曲已放空：立即转正（正常情况下 progress 到 1 时旧曲刚好放完；
	// 触发偏晚时斜坡没走完也直接补满增益，避免主声道静音等待）。
	const bool cur_drained = eof && sample_rate > 0 &&
		queued_frames() <= static_cast<std::uint64_t>(sample_rate / 100);
	if (progress >= 1.0 || (cur_drained && next_fed_frames > 0))
	{
		promote_fade();
		return;
	}

	const float g = static_cast<float>(std::clamp(progress, 0.0, 1.0));
	if (active)
		SDL_SetAudioStreamGain(active, volume * (1.0f - g));
	if (fade_stream)
		SDL_SetAudioStreamGain(fade_stream, volume * g);

	if (!did_work)
		cv.wait_for(lock, std::chrono::milliseconds(10));
}

// 淡化完成：淡入流转正为喂料流，解码器/时长/标题切换到新曲。
void AudioEngine::Impl::promote_fade()
{
	// 旧流若是设备宿主流（首次淡化）只清数据、保持绑定——宿主流由
	// SDL_OpenAudioDeviceStream 创建，销毁它会连设备一起关掉。
	if (active == stream)
	{
		if (stream)
			SDL_ClearAudioStream(stream);
	}
	else if (active)
	{
		SDL_UnbindAudioStream(active);
		SDL_DestroyAudioStream(active);
	}
	active = fade_stream;
	fade_stream = nullptr;
	if (active)
		SDL_SetAudioStreamGain(active, volume);

	decoder = std::move(next_decoder);
	sample_rate = next_rate;
	duration_ms = next_duration_ms;
	title = next_title;
	active_path = next_promote_path;
	seek_base_ms = 0.0;
	fed_frames = next_fed_frames;
	eof = false;
	eof_last_queued = 0;
	eof_stalls = 0;
	// 淡入声道的滤波状态无缝接管（两路各自滤波，互不污染）。
	eq = std::move(eq_fade);
	eq_fade = Equalizer{};
	// ReplayGain 系数同理接管。
	track_gain_db = next_gain_db;
	track_gain_factor = next_gain_factor;
	next_gain_db = 0.0f;
	next_gain_factor = 1.0f;
	next_rate = 0;
	next_duration_ms = 0.0;
	next_title.clear();
	next_promote_path.clear();
	next_fed_frames = 0;
	fading = false;
	// 消费掉这次「下一首」指令：UI 检测到 advance_seq 后会把队列对齐
	// 并推来新的下一首。不清空的话，转正后立刻又满足触发窗口，会把
	// 刚转正的这首再淡入一遍。
	next_path.clear();
	++advance_seq;
	advance_target_id = next_target_id;
	playback_id = ++last_playback_id;
	// 新曲从自己的 0 时刻重新计时，旧曲的频谱帧必须全部作废。
	spectrum.reset();
	update_position();
}

void AudioEngine::Impl::run()
{
	std::unique_lock lock(mutex);
	while (!quit)
	{
		if (play_requested)
		{
			const std::string path = std::move(play_path);
			playback_id = requested_playback_id;
			play_requested = false;
			pause_requested = false;
			restart_requested = false;
			seek_request_ms = -1.0;
			position_ms = 0.0;
			duration_ms = 0.0;
			title = display_name(path);
			error.clear();
			state = PlayerState::Loading;

			// 打开文件与解析时长可能较慢（尤其 MP3），不要持锁阻塞 UI。
			const MidiConfig midi_snapshot = midi_config;
			lock.unlock();
			Decoder next;
			next.set_midi_config(midi_snapshot);
			std::string decode_error;
			bool ok = false;
			double next_duration = 0.0;
			int opened_rate = 0;
			try
			{
				ok = next.open(path_from_utf8(path), &decode_error);
				if (ok)
				{
					// MIDI 在这里加载运行时与音色（不持锁）；其它格式是空操作。
					ok = next.prepare(&decode_error);
					if (ok)
					{
						next_duration = next.duration_ms();
						opened_rate = next.sample_rate();
					}
				}
			}
			catch (const std::exception& error)
			{
				decode_error = std::string("无法解析文件路径: ") + error.what();
				next.close();
			}
			lock.lock();

			if (quit)
			{
				next.close();
				break;
			}
			if (play_requested || stop_requested)
			{
				next.close();
				continue;
			}
			if (!ok)
			{
				clear_track();
				title = display_name(path);
				state = PlayerState::Error;
				error = decode_error.empty() ? "无法打开音频文件" : decode_error;
				continue;
			}

			// 上一首可能正处于交叉淡化：停掉并把喂料流归位到宿主流
			// （内部会清空宿主流缓冲并复位增益）。
			reset_feeding();
			decoder = std::move(next);
			sample_rate = opened_rate;
			duration_ms = next_duration;
			active_path = path;
			fed_frames = 0;
			seek_base_ms = 0.0;
			eof = false;
			eof_last_queued = 0;
			eof_stalls = 0;
			// 换曲即按新采样率重配均衡器并清状态，丢弃上一首的余响。
			eq.configure(sample_rate, eq_next);
			eq.reset();
			eq_dirty = false;
			spectrum.reset();

			SDL_AudioSpec spec = {};
			spec.format = SDL_AUDIO_F32;
			spec.channels = 2;
			spec.freq = sample_rate;
			if (!SDL_SetAudioStreamFormat(stream, &spec, nullptr))
			{
				state = PlayerState::Error;
				error = std::string("设置音频流格式失败: ") + SDL_GetError();
				decoder.close();
				sample_rate = 0;
				continue;
			}

			SDL_SetAudioStreamFrequencyRatio(stream, static_cast<float>(speed));
			state = PlayerState::Playing;
			if (!SDL_ResumeAudioStreamDevice(stream))
			{
				state = PlayerState::Error;
				error = std::string("启动音频设备失败: ") + SDL_GetError();
				SDL_PauseAudioStreamDevice(stream);
				continue;
			}
			update_position();
			continue;
		}

		if (stop_requested)
		{
			stop_requested = false;
			clear_track();
			continue;
		}
		if (!decoder.is_open())
		{
			update_position();
			cv.wait_for(lock, std::chrono::milliseconds(50));
			continue;
		}
		// 换了目标时，不能继续播已经打开的旧淡入流或无缝预读。
		if (next_decoder.is_open() && next_promote_path != next_path)
			cancel_fade();
		if (seek_request_ms >= 0.0)
		{
			const double target = seek_request_ms;
			seek_request_ms = -1.0;
			apply_seek(target);
			continue;
		}
		if (speed_dirty)
		{
			speed_dirty = false;
			if (stream)
				SDL_SetAudioStreamFrequencyRatio(stream, static_cast<float>(speed));
			if (fade_stream)
				SDL_SetAudioStreamFrequencyRatio(fade_stream, static_cast<float>(speed));
			continue;
		}
		// EQ 参数变更：丢弃旧系数音频并从听感位置重填，即时生效。
		// 清掉标记（即使淡化中被跳过也要清，否则每轮循环反复尝试）。
		if (eq_flush_requested)
		{
			eq_flush_requested = false;
			apply_eq_flush();
			continue;
		}
		if (restart_requested)
		{
			restart_requested = false;
			if (decoder.is_open())
			{
				// 重播视为用户干预：放弃进行中的淡化（喂料流保持，格式不变）。
				cancel_fade();
				if (active)
					SDL_ClearAudioStream(active);
				decoder.seek(0);
				fed_frames = 0;
				seek_base_ms = 0.0;
				eof = false;
				eof_last_queued = 0;
				eof_stalls = 0;
				eq.reset();
				spectrum.reset();
				state = PlayerState::Playing;
				playback_id = ++last_playback_id;
				SDL_ResumeAudioStreamDevice(stream);
				update_position();
			}
			continue;
		}
		if (device_recover_requested)
		{
			device_recover_requested = false;
			recover_output_locked();
			continue;
		}
		if (pause_requested)
		{
			if (state == PlayerState::Playing)
			{
				update_position();
				// 暂停淡出（约 70ms）：流增益从当前音量斜坡到 0 再挂起，
				// 避免直接暂停产生的「啪」声；挂起后恢复增益，恢复播放
				// 时再淡入。持锁 70ms 一次，感知不到。
				const float base = volume;
				for (int i = 6; i >= 0; --i)
				{
					const float g = base * static_cast<float>(i) / 6.0f;
					SDL_SetAudioStreamGain(stream, g);
					if (active && active != stream)
						SDL_SetAudioStreamGain(active, g);
					cv.wait_for(lock, std::chrono::milliseconds(10));
				}
				SDL_PauseAudioStreamDevice(stream);
				SDL_SetAudioStreamGain(stream, base);
				if (active && active != stream)
					SDL_SetAudioStreamGain(active, base);
				state = PlayerState::Paused;
			}
			update_position();
			cv.wait_for(lock, std::chrono::milliseconds(20));
			continue;
		}
		if (state == PlayerState::Paused)
		{
			// 恢复淡入：先以 0 增益解除挂起，再斜坡回到当前音量。
			const float base = volume;
			SDL_SetAudioStreamGain(stream, 0.0f);
			if (active && active != stream)
				SDL_SetAudioStreamGain(active, 0.0f);
			SDL_ResumeAudioStreamDevice(stream);
			for (int i = 1; i <= 6; ++i)
			{
				const float g = base * static_cast<float>(i) / 6.0f;
				SDL_SetAudioStreamGain(stream, g);
				if (active && active != stream)
					SDL_SetAudioStreamGain(active, g);
				cv.wait_for(lock, std::chrono::milliseconds(10));
			}
			state = PlayerState::Playing;
			continue;
		}
		if (state == PlayerState::Ended || state == PlayerState::Error)
		{
			update_position();
			cv.wait_for(lock, std::chrono::milliseconds(50));
			continue;
		}
		if (fading)
		{
			fade_step(lock);
			continue;
		}

		// 交叉淡化触发：本曲「可听」剩余时长进入淡化窗口即开始准备
		// 下一首。喂料比播放最多超前 1.5 秒缓冲，短曲会早早解码到头
		// （eof），但缓冲里还有没放完的声音——因此触发不能要求 !eof，
		// 且必须放在 eof 分支之前，否则会被自然结束检测抢走。
		// 没有可听剩余（position 已到头）时不触发。
		if (crossfade_enabled && !next_path.empty() &&
			decoder.is_open() && duration_ms > 0.0 && sample_rate > 0)
		{
			const double fade_ms = crossfade_seconds * 1000.0;
			if (fade_ms > 0.0 && duration_ms > fade_ms * 1.5 &&
				duration_ms - position_ms <= fade_ms &&
				duration_ms - position_ms > 0.0)
			{
				const std::string fade_target = next_path;
				// 打开下一首可能较慢（MP3 解析），不要持锁阻塞 UI。
				const MidiConfig fade_midi_snapshot = midi_config;
				lock.unlock();
				Decoder nd;
				nd.set_midi_config(fade_midi_snapshot);
				std::string nd_error;
				bool nd_ok = false;
				double nd_duration = 0.0;
				int nd_rate = 0;
				try
				{
					nd_ok = nd.open(path_from_utf8(fade_target), &nd_error);
					if (nd_ok)
					{
						// MIDI 淡入同样要提前准备音色，避免在锁内加载。
						nd_ok = nd.prepare(&nd_error);
						if (nd_ok)
						{
							nd_duration = nd.duration_ms();
							nd_rate = nd.sample_rate();
						}
					}
				}
				catch (const std::exception& e)
				{
					nd_error = std::string("无法解析文件路径: ") + e.what();
					nd.close();
					nd_ok = false;
				}
				lock.lock();

				if (quit)
				{
					nd.close();
					break;
				}
				// 打开期间来了其它命令（切歌/停止/seek/暂停/重播）或
				// 下一首目标已被换掉：放弃这次淡化，交给下一轮循环。
				// 注意 eof 是预期状态（短曲早已解码到头），不算失效。
				const bool still_valid = !play_requested && !stop_requested &&
					!restart_requested && !pause_requested &&
					seek_request_ms < 0.0 && !fading &&
					decoder.is_open() && state == PlayerState::Playing &&
					fade_target == next_path;
				if (!still_valid)
				{
					nd.close();
					continue;
				}
				if (!nd_ok || nd_rate <= 0)
				{
					// 下一首打不开：清掉目标，走自然结束（UI 的 Ended
					// 流程会给出提示）。
					next_path.clear();
					continue;
				}

				// 建第二条流绑到同一设备：SDL 自动做两路混音与重采样，
				// 两首采样率不同也能交叉淡化。目标格式取逻辑设备的格式
				// （即初始化时申请的 F32/2/48k）。
				SDL_AudioStream* fade = nullptr;
				if (device != 0)
				{
					SDL_AudioSpec dev_spec = {};
					int dev_frames = 0;
					if (SDL_GetAudioDeviceFormat(device, &dev_spec, &dev_frames))
					{
						SDL_AudioSpec in = {};
						in.format = SDL_AUDIO_F32;
						in.channels = 2;
						in.freq = nd_rate;
						fade = SDL_CreateAudioStream(&in, &dev_spec);
						if (fade && !SDL_BindAudioStream(device, fade))
						{
							SDL_DestroyAudioStream(fade);
							fade = nullptr;
						}
					}
				}
				if (!fade)
				{
					next_path.clear();
					continue;
				}

				SDL_SetAudioStreamGain(fade, 0.0f);
				SDL_SetAudioStreamFrequencyRatio(fade, static_cast<float>(speed));
				fade_stream = fade;
				next_decoder = std::move(nd);
				next_rate = nd_rate;
				next_duration_ms = nd_duration;
				next_title = display_name(fade_target);
				next_promote_path = fade_target;
				next_fed_frames = 0;
				stereo_next.resize(static_cast<std::size_t>(kChunkFrames) * 2);
				eq_fade.configure(next_rate, eq_next);
				eq_fade.reset();
				fade_total_ms = fade_ms;
				fading = true;
				continue;
			}
		}

		// 真 gapless（M5 验收）：交叉淡化关闭时，本曲解码到头且残留缓冲
		// 只剩 ~200ms 就拼接下一首——不清流、不暂停，新样本直接排在旧
		// 尾巴后面（同一 FIFO 流，边界零间隙）。仅当前后采样率相同时
		// 启用：流的输入格式是按当前曲目设置的，带缓冲改格式会错乱旧尾。
		if (eof && !fading && !crossfade_enabled)
		{
			// 懒预载：本曲解码到头才打开下一首（不持锁，MP3 解析较慢）。
			if (!next_decoder.is_open() && !next_path.empty())
			{
				const std::string gapless_target = next_path;
				const MidiConfig gap_midi_snapshot = midi_config;
				lock.unlock();
				Decoder nd;
				nd.set_midi_config(gap_midi_snapshot);
				std::string nd_error;
				bool nd_ok = false;
				try
				{
					nd_ok = nd.open(path_from_utf8(gapless_target), &nd_error);
					if (nd_ok)
						nd_ok = nd.prepare(&nd_error);
				}
				catch (const std::exception& e)
				{
					nd_error = std::string("无法解析文件路径: ") + e.what();
					nd.close();
				}
				lock.lock();
				if (quit)
				{
					nd.close();
					break;
				}
				// 打开期间来了其它命令或目标已换：放弃本次预载。
				const bool still_valid = !play_requested && !stop_requested &&
					!restart_requested && !pause_requested &&
					seek_request_ms < 0.0 && eof &&
					gapless_target == next_path;
				if (!still_valid)
				{
					nd.close();
				}
				else if (nd_ok && nd.sample_rate() > 0)
				{
					next_decoder = std::move(nd);
					next_rate = next_decoder.sample_rate();
					next_duration_ms = next_decoder.duration_ms();
					next_title = display_name(gapless_target);
					next_promote_path = gapless_target;
					stereo_next.resize(static_cast<std::size_t>(kChunkFrames) * 2);
					// RG 系数随目标由 set_next_file 一并预载。
				}
				else
				{
					next_path.clear();   // 打不开：走自然结束
				}
			}
			if (next_decoder.is_open() && next_rate == sample_rate)
			{
				const std::uint64_t queued = queued_frames();
				const std::uint64_t gapless_tail = sample_rate > 0
					? static_cast<std::uint64_t>(sample_rate / 5) : 1;   // ~200ms
				if (queued <= gapless_tail)
				{
					// 无缝转正：宿主流保持绑定与缓冲，新曲目样本 FIFO 排在
					// 旧尾之后。时间轴以负 seek_base 补偿未播完的旧尾——
					// update_position 钳到 0，恰在拼接边界归零回升。
					decoder = std::move(next_decoder);
					sample_rate = next_rate;
					duration_ms = next_duration_ms;
					title = next_title;
					active_path = next_promote_path;
					seek_base_ms = -static_cast<double>(queued) * 1000.0
						/ static_cast<double>(sample_rate);
					fed_frames = 0;
					eq.reset();   // 新曲目滤波状态复位（无淡化路径）
					track_gain_db = next_gain_db;
					track_gain_factor = next_gain_factor;
					next_gain_db = 0.0f;
					next_gain_factor = 1.0f;
					eof = false;
					eof_last_queued = 0;
					eof_stalls = 0;
					spectrum.reset();
					next_rate = 0;
					next_duration_ms = 0.0;
					next_title.clear();
					next_promote_path.clear();
					next_fed_frames = 0;
					// 通知 UI 对齐队列/历史（与交叉淡化转正同一机制）。
					++advance_seq;
					advance_target_id = next_target_id;
					playback_id = ++last_playback_id;
					// 消费掉拼接目标：否则下一首播到头会把同一文件再拼
					// 一次，无限循环。UI 会在队列对齐后重新推送。
					next_path.clear();
					update_position();
					continue;
				}
				update_position();
				cv.wait_for(lock, std::chrono::milliseconds(10));
				continue;
			}
			// 采样率不同或无下一首：落到下面的自然结束（UI 正常切歌）。
		}

		// 自然结束检测：交叉淡化不可用（未开/无下一首/打开失败/曲目太短）
		// 时走这里，语义与旧版完全一致。
		if (eof && !fading)
		{
			update_position();
			// SDL 的设备缓冲里可能还压着近一秒音频，严格等队列归零会让状态
			// 永远停在 Playing（自动下一首永不触发）；但一刀切地提前判定又
			// 会截掉结尾。这里等到队列真正见底，只有连续 0.4 秒不再减少
			// （设备停摆）才兜底。
			const std::uint64_t queued = queued_frames();
			const std::uint64_t tail = sample_rate > 0
				? static_cast<std::uint64_t>(sample_rate / 50) : 1;   // 约 20ms
			bool finish = queued <= tail;
			if (!finish)
			{
				if (queued < eof_last_queued)
				{
					eof_last_queued = queued;   // 还在消费
					eof_stalls = 0;
				}
				else if (eof_last_queued == 0)
				{
					eof_last_queued = queued;
				}
				else
				{
					finish = ++eof_stalls > 40;
				}
			}
			if (finish)
			{
				eof_last_queued = 0;
				eof_stalls = 0;
				SDL_PauseAudioStreamDevice(stream);
				position_ms = duration_ms;
				state = PlayerState::Ended;
			}
			else
			{
				cv.wait_for(lock, std::chrono::milliseconds(10));
			}
			continue;
		}

		if (static_cast<std::int64_t>(queued_frames() * kBytesPerStereoFrame) >=
			target_bytes())
		{
			update_position();
			cv.wait_for(lock, std::chrono::milliseconds(10));
			continue;
		}

		const std::uint64_t got = decoder.read_stereo(stereo.data(), kChunkFrames);
		if (got == 0)
		{
			eof = true;
			continue;
		}
		// 均衡器设置变化：重算系数但保留滤波状态，切换无咔嗒声。
		if (eq_dirty)
		{
			eq.configure(sample_rate, eq_next);
			eq_dirty = false;
		}
		eq.process(stereo.data(), got);
		// 频谱取 EQ 之后的 PCM（与听感一致），时间戳用喂料位置；
		// UI 读的时候按可听位置回溯，抵消缓冲超前。
		spectrum.push(stereo.data(), got,
			seek_base_ms + static_cast<double>(fed_frames) * 1000.0 /
				static_cast<double>(sample_rate), sample_rate);
		SDL_PutAudioStreamData(active, stereo.data(),
			static_cast<int>(got * kBytesPerStereoFrame));
		fed_frames += got;
		update_position();
	}
	decoder.close();
}

AudioEngine::AudioEngine() : impl_(std::make_unique<Impl>()) {}

AudioEngine::~AudioEngine()
{
	shutdown();
}

bool AudioEngine::initialize()
{
	Impl& self = *impl_;
	std::lock_guard lock(self.mutex);
	if (self.initialized)
		return true;

	if ((SDL_WasInit(SDL_INIT_AUDIO) & static_cast<SDL_InitFlags>(SDL_INIT_AUDIO)) == 0)
	{
		if (!SDL_InitSubSystem(SDL_INIT_AUDIO))
		{
			self.state = PlayerState::Error;
			self.error = std::string("SDL 音频初始化失败: ") + SDL_GetError();
			return false;
		}
		self.owns_audio = true;
	}

	SDL_AudioSpec spec = {};
	spec.format = SDL_AUDIO_F32;
	spec.channels = 2;
	spec.freq = 48000;
	// 不用 SDL_OpenAudioDeviceStream：它打开的设备禁止再绑定第二条流
	// （交叉淡化的淡入流需要绑到同一设备混音）。手动开逻辑设备 + 建流
	// 绑定，设备格式固定为 F32 / 双声道 / 48 kHz，采样率转换由流完成。
	self.device = self.open_with_fallback(self.desired_device, spec);
	if (self.device == 0)
	{
		self.state = PlayerState::Error;
		self.error = std::string("打开音频设备失败: ") + SDL_GetError();
		if (self.owns_audio)
		{
			SDL_QuitSubSystem(SDL_INIT_AUDIO);
			self.owns_audio = false;
		}
		return false;
	}
	self.stream = SDL_CreateAudioStream(&spec, &spec);
	if (!self.stream || !SDL_BindAudioStream(self.device, self.stream))
	{
		const std::string reason = self.stream
			? std::string("绑定音频流失败: ") + SDL_GetError()
			: std::string("创建音频流失败: ") + SDL_GetError();
		if (self.stream)
			SDL_DestroyAudioStream(self.stream);
		self.stream = nullptr;
		SDL_CloseAudioDevice(self.device);
		self.device = 0;
		self.state = PlayerState::Error;
		self.error = reason;
		if (self.owns_audio)
		{
			SDL_QuitSubSystem(SDL_INIT_AUDIO);
			self.owns_audio = false;
		}
		return false;
	}

	SDL_SetAudioStreamGain(self.stream, self.volume);
	self.active = self.stream;
	self.stereo.resize(static_cast<std::size_t>(kChunkFrames) * 2);
	self.worker = std::thread([&self] { self.run(); });
	self.initialized = true;
	return true;
}

void AudioEngine::shutdown()
{
	Impl& self = *impl_;
	{
		std::lock_guard lock(self.mutex);
		if (!self.initialized)
			return;
		self.quit = true;
		self.cv.notify_all();
	}
	if (self.worker.joinable())
		self.worker.join();
	// 先拆掉绑在设备上的所有流（淡入流/转正后的喂料流/主流），再关
	// 逻辑设备，最后退出音频子系统。
	{
		std::lock_guard lock(self.mutex);
		self.cancel_fade();
		if (self.active && self.active != self.stream)
		{
			SDL_UnbindAudioStream(self.active);
			SDL_DestroyAudioStream(self.active);
		}
		self.active = nullptr;
	}
	if (self.stream)
	{
		SDL_UnbindAudioStream(self.stream);
		SDL_DestroyAudioStream(self.stream);
		self.stream = nullptr;
	}
	if (self.device != 0)
	{
		SDL_CloseAudioDevice(self.device);
		self.device = 0;
	}
	{
		std::lock_guard lock(self.mutex);
		self.decoder.close();
		self.initialized = false;
		self.state = PlayerState::Stopped;
	}
	// 主线程还在、CRT/SDL 未收尾时先join缓存 worker 并解除映射；
	// 留给全局静态析构阶段做这些事会在退出时触发堆损坏。
	PcmCache::shutdown();
	if (self.owns_audio)
	{
		SDL_QuitSubSystem(SDL_INIT_AUDIO);
		self.owns_audio = false;
	}
}

AudioEngine::PlayRequest AudioEngine::play_file(std::string path,
	std::optional<std::uint64_t> expected_advance)
{
	Impl& self = *impl_;
	std::lock_guard lock(self.mutex);
	if (expected_advance && *expected_advance != self.advance_seq)
		return { 0, self.advance_seq };
	self.play_path = std::move(path);
	self.next_path.clear();
	self.requested_playback_id = ++self.last_playback_id;
	self.play_requested = true;
	self.stop_requested = false;
	self.pause_requested = false;
	self.restart_requested = false;
	self.seek_request_ms = -1.0;
	self.cv.notify_all();
	return { self.requested_playback_id, self.advance_seq };
}

void AudioEngine::pause()
{
	Impl& self = *impl_;
	std::lock_guard lock(self.mutex);
	self.pause_requested = true;
	self.cv.notify_all();
}

void AudioEngine::resume()
{
	Impl& self = *impl_;
	std::lock_guard lock(self.mutex);
	self.pause_requested = false;
	if (self.state == PlayerState::Ended)
		self.restart_requested = true;
	self.cv.notify_all();
}

void AudioEngine::toggle_pause()
{
	Impl& self = *impl_;
	std::lock_guard lock(self.mutex);
	if (self.state == PlayerState::Playing)
	{
		self.pause_requested = true;
	}
	else if (self.state == PlayerState::Paused)
	{
		self.pause_requested = false;
	}
	else if (self.state == PlayerState::Ended)
	{
		self.pause_requested = false;
		self.restart_requested = true;
	}
	self.cv.notify_all();
}

void AudioEngine::recover_device()
{
	Impl& self = *impl_;
	std::lock_guard lock(self.mutex);
	self.device_recover_requested = true;
	self.cv.notify_all();
}

unsigned int AudioEngine::output_device() const
{
	Impl& self = *impl_;
	std::lock_guard lock(self.mutex);
	return static_cast<unsigned int>(self.device);
}

void AudioEngine::set_output_device(unsigned int device_id)
{
	Impl& self = *impl_;
	{
		std::lock_guard lock(self.mutex);
		const auto want = static_cast<SDL_AudioDeviceID>(device_id);
		if (self.desired_device == want && self.device != 0)
			return;   // 期望未变且设备已打开，无需重建
		self.desired_device = want;
		if (!self.initialized)
			return;
		self.device_recover_requested = true;
	}
	self.cv.notify_all();
}

unsigned int AudioEngine::desired_output_device() const
{
	Impl& self = *impl_;
	std::lock_guard lock(self.mutex);
	return static_cast<unsigned int>(self.desired_device);
}

std::vector<OutputDeviceInfo> enumerate_playback_devices()
{
	std::vector<OutputDeviceInfo> out;
	int count = 0;
	SDL_AudioDeviceID* ids = SDL_GetAudioPlaybackDevices(&count);
	if (!ids)
		return out;
	for (int i = 0; i < count; ++i)
	{
		const char* name = SDL_GetAudioDeviceName(ids[i]);
		out.push_back(OutputDeviceInfo{ static_cast<unsigned int>(ids[i]), name ? name : "" });
	}
	SDL_free(ids);
	return out;
}

void AudioEngine::set_track_gain(float gain_db)
{
	Impl& self = *impl_;
	std::lock_guard lock(self.mutex);
	self.track_gain_db = gain_db;
	self.track_gain_factor = std::pow(10.0f, gain_db / 20.0f);
	self.cv.notify_all();
}

void AudioEngine::stop()
{
	Impl& self = *impl_;
	std::lock_guard lock(self.mutex);
	self.stop_requested = true;
	self.play_requested = false;
	self.next_path.clear();
	self.cv.notify_all();
}

bool AudioEngine::seek(double position_ms, std::uint64_t playback_id)
{
	Impl& self = *impl_;
	std::lock_guard lock(self.mutex);
	if (self.play_requested || self.playback_id != playback_id)
		return false;
	self.seek_request_ms = position_ms;
	self.cv.notify_all();
	return true;
}

void AudioEngine::set_volume(float volume)
{
	Impl& self = *impl_;
	volume = std::clamp(volume, 0.0f, 1.0f);
	std::lock_guard lock(self.mutex);
	self.volume = volume;
	// 淡化期间两路增益由 worker 按斜坡每轮重设（最多滞后 10ms），
	// 这里只改非淡化期的喂料流，避免把斜坡砸平。
	if (!self.fading)
	{
		if (self.active)
			SDL_SetAudioStreamGain(self.active, volume);
		if (self.stream && self.active != self.stream)
			SDL_SetAudioStreamGain(self.stream, volume);
	}
}

void AudioEngine::set_crossfade(bool enabled, double seconds)
{
	Impl& self = *impl_;
	std::lock_guard lock(self.mutex);
	self.crossfade_enabled = enabled;
	self.crossfade_seconds = std::clamp(seconds, 0.5, 12.0);
	self.cv.notify_all();
}

bool AudioEngine::set_next_file(std::string path,
	std::uint64_t expected_advance, float gain_db, std::uint64_t target_id)
{
	Impl& self = *impl_;
	std::lock_guard lock(self.mutex);
	if (expected_advance != self.advance_seq)
		return false;
	self.next_path = std::move(path);
	self.next_target_id = target_id;
	self.next_gain_db = gain_db;
	self.next_gain_factor = std::pow(10.0f, gain_db / 20.0f);
	self.cv.notify_all();
	return true;
}

void AudioEngine::set_speed(double speed)
{
	Impl& self = *impl_;
	std::lock_guard lock(self.mutex);
	self.speed = std::clamp(speed, 0.5, 2.0);
	self.speed_dirty = true;
	self.cv.notify_all();
}

double AudioEngine::speed() const
{
	Impl& self = *impl_;
	std::lock_guard lock(self.mutex);
	return self.speed;
}

void AudioEngine::set_equalizer(const EqSettings& settings)
{
	Impl& self = *impl_;
	std::lock_guard lock(self.mutex);
	self.eq_next = settings;
	self.eq_dirty = true;
	// 参数变了就请求即时刷新：丢弃旧缓冲、从听感位置用新系数重填。
	self.eq_flush_requested = true;
	self.cv.notify_all();
}

void AudioEngine::set_midi_config(const MidiConfig& settings)
{
	Impl& self = *impl_;
	std::lock_guard lock(self.mutex);
	self.midi_config = settings;
	self.cv.notify_all();
}

Snapshot AudioEngine::snapshot() const
{
	const Impl& self = *impl_;
	std::lock_guard lock(self.mutex);
	Snapshot result;
	result.state = self.state;
	result.position_ms = self.position_ms;
	result.duration_ms = self.duration_ms;
	result.volume = self.volume;
	result.title = self.title;
	result.error = self.error;
	result.advance_seq = self.advance_seq;
	result.advance_target_id = self.advance_target_id;
	result.playback_id = self.playback_id;
	result.advance_path = self.active_path;
	result.decoded_ranges = self.decoder.pcm_decode_ranges();
	return result;
}

std::string AudioEngine::last_error() const
{
	const Impl& self = *impl_;
	std::lock_guard lock(self.mutex);
	return self.error;
}

void AudioEngine::read_spectrum(float* out, std::size_t n) const
{
	if (!out || n == 0)
		return;
	const Impl& self = *impl_;
	double audible_ms = 0.0;
	bool playing = false;
	{
		std::lock_guard lock(self.mutex);
		playing = self.state == PlayerState::Playing;
		audible_ms = self.position_ms;
	}
	if (!playing)
	{
		std::fill(out, out + n, 0.0f);
		return;
	}
	self.spectrum.sample(audible_ms, out, n);
}

} // namespace music::audio
