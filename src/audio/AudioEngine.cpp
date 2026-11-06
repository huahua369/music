// AudioEngine.cpp: 后台解码线程 + SDL3 音频流输出。
#include "AudioEngine.h"

#include "Decoder.h"
#include "Dsp.h"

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

	// 命令（受 mutex 保护）
	bool play_requested = false;
	std::string play_path;
	bool stop_requested = false;
	bool pause_requested = false;
	bool restart_requested = false;
	double seek_request_ms = -1.0;
	float volume = 0.8f;
	EqSettings eq_next;              // 新的均衡器设置，worker 应用后清脏标记
	bool eq_dirty = false;

	// 快照（受 mutex 保护）
	PlayerState state = PlayerState::Stopped;
	double position_ms = 0.0;
	double duration_ms = 0.0;
	std::string title;
	std::string error;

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

	void run();
	void clear_track();
	void apply_seek(double target_ms);
	void update_position();
	std::uint64_t queued_frames() const;
	std::int64_t target_bytes() const;
};

std::uint64_t AudioEngine::Impl::queued_frames() const
{
	if (!stream)
		return 0;
	const int queued = SDL_GetAudioStreamQueued(stream);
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
	if (stream)
		SDL_ClearAudioStream(stream);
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
	error.clear();
	state = PlayerState::Stopped;
}

void AudioEngine::Impl::apply_seek(double target_ms)
{
	if (!decoder.is_open() || sample_rate <= 0)
		return;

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
		SDL_PauseAudioStreamDevice(stream);
	}
	position_ms = seek_base_ms;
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
			lock.unlock();
			Decoder next;
			std::string decode_error;
			bool ok = false;
			double next_duration = 0.0;
			int next_rate = 0;
			try
			{
				ok = next.open(path_from_utf8(path), &decode_error);
				if (ok)
				{
					next_duration = next.duration_ms();
					next_rate = next.sample_rate();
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

			if (stream)
				SDL_ClearAudioStream(stream);
			decoder = std::move(next);
			sample_rate = next_rate;
			duration_ms = next_duration;
			fed_frames = 0;
			seek_base_ms = 0.0;
			eof = false;
			eof_last_queued = 0;
			eof_stalls = 0;
			// 换曲即按新采样率重配均衡器并清状态，丢弃上一首的余响。
			eq.configure(sample_rate, eq_next);
			eq.reset();
			eq_dirty = false;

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
		if (seek_request_ms >= 0.0)
		{
			const double target = seek_request_ms;
			seek_request_ms = -1.0;
			apply_seek(target);
			continue;
		}
		if (restart_requested)
		{
			restart_requested = false;
			if (decoder.is_open())
			{
			if (stream)
				SDL_ClearAudioStream(stream);
			decoder.seek(0);
			fed_frames = 0;
			seek_base_ms = 0.0;
			eof = false;
			eof_last_queued = 0;
			eof_stalls = 0;
			eq.reset();
			state = PlayerState::Playing;
				SDL_ResumeAudioStreamDevice(stream);
				update_position();
			}
			continue;
		}
		if (pause_requested)
		{
			if (state == PlayerState::Playing)
			{
				update_position();
				SDL_PauseAudioStreamDevice(stream);
				state = PlayerState::Paused;
			}
			update_position();
			cv.wait_for(lock, std::chrono::milliseconds(20));
			continue;
		}
		if (state == PlayerState::Paused)
		{
			SDL_ResumeAudioStreamDevice(stream);
			state = PlayerState::Playing;
			continue;
		}
		if (state == PlayerState::Ended || state == PlayerState::Error)
		{
			update_position();
			cv.wait_for(lock, std::chrono::milliseconds(50));
			continue;
		}
		if (eof)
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
		SDL_PutAudioStreamData(stream, stereo.data(),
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
	self.stream = SDL_OpenAudioDeviceStream(
		SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, nullptr, nullptr);
	if (!self.stream)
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

	SDL_SetAudioStreamGain(self.stream, self.volume);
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
	if (self.stream)
	{
		SDL_DestroyAudioStream(self.stream);
		self.stream = nullptr;
	}
	{
		std::lock_guard lock(self.mutex);
		self.decoder.close();
		self.initialized = false;
		self.state = PlayerState::Stopped;
	}
	if (self.owns_audio)
	{
		SDL_QuitSubSystem(SDL_INIT_AUDIO);
		self.owns_audio = false;
	}
}

void AudioEngine::play_file(std::string path)
{
	Impl& self = *impl_;
	std::lock_guard lock(self.mutex);
	self.play_path = std::move(path);
	self.play_requested = true;
	self.stop_requested = false;
	self.pause_requested = false;
	self.restart_requested = false;
	self.seek_request_ms = -1.0;
	self.cv.notify_all();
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

void AudioEngine::stop()
{
	Impl& self = *impl_;
	std::lock_guard lock(self.mutex);
	self.stop_requested = true;
	self.play_requested = false;
	self.cv.notify_all();
}

void AudioEngine::seek(double position_ms)
{
	Impl& self = *impl_;
	std::lock_guard lock(self.mutex);
	self.seek_request_ms = position_ms;
	self.cv.notify_all();
}

void AudioEngine::set_volume(float volume)
{
	Impl& self = *impl_;
	volume = std::clamp(volume, 0.0f, 1.0f);
	std::lock_guard lock(self.mutex);
	self.volume = volume;
	if (self.stream)
		SDL_SetAudioStreamGain(self.stream, volume);
}

void AudioEngine::set_equalizer(const EqSettings& settings)
{
	Impl& self = *impl_;
	std::lock_guard lock(self.mutex);
	self.eq_next = settings;
	self.eq_dirty = true;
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
	return result;
}

std::string AudioEngine::last_error() const
{
	const Impl& self = *impl_;
	std::lock_guard lock(self.mutex);
	return self.error;
}

} // namespace music::audio
