#pragma once

#include <memory>
#include <string>

namespace music::audio {

enum class PlayerState {
	Stopped,
	Loading,
	Playing,
	Paused,
	Ended,
	Error,
};

const char* to_string(PlayerState state);

struct Snapshot {
	PlayerState state = PlayerState::Stopped;
	double position_ms = 0.0;
	double duration_ms = 0.0;
	float volume = 0.8f;
	std::string title;
	std::string error;
};

// 后台解码 + SDL3 输出。所有命令线程安全，UI 每帧读取 snapshot()。
class AudioEngine {
public:
	AudioEngine();
	~AudioEngine();

	AudioEngine(const AudioEngine&) = delete;
	AudioEngine& operator=(const AudioEngine&) = delete;

	bool initialize();
	void shutdown();

	void play_file(std::string path);
	void pause();
	void resume();
	void toggle_pause();
	void stop();
	void seek(double position_ms);
	void set_volume(float volume);

	Snapshot snapshot() const;
	std::string last_error() const;

private:
	struct Impl;
	std::unique_ptr<Impl> impl_;
};

} // namespace music::audio
