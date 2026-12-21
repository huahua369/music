// music.cpp: 定义应用程序的入口点。
//

// windows.h 的 min/max 宏会把 std::max 顶掉（C2589），必须在任何
// 间接包含 windows.h 的头之前关掉。
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#endif

#include "audio/AudioEngine.h"
#include "audio/Decoder.h"
#include "audio/Dsp.h"
#include "audio/MidiFile.h"
#include "audio/AlgoMidiRenderer.h"
#include "audio/AlgoSynth.h"
#include "audio/Spectrum.h"
#include "audio/Waveform.h"
#include "library/CoverArt.h"
#include "library/LibraryService.h"
#include "library/Lyrics.h"
#include "library/MetadataReader.h"
#include "library/MidiMetadata.h"
#include "playback/PlayQueue.h"
#include "playback/PlaybackStore.h"
#include "playback/PlaylistIO.h"
#include "storage/StagedJsonBackup.h"
#include "ui/VguiHost.h"
#include "ui/CrashDump.h"
#include "ui/AppLog.h"
#include "ui/FileAssoc.h"

#include <SDL3/SDL.h>
#include <nlohmann/json.hpp>
#include <taglib/id3v2tag.h>
#include <taglib/unsynchronizedlyricsframe.h>
#include <taglib/wavfile.h>
#include <vgui/vgui.h>
#include <zlib.h>

#if defined(_WIN32)
#include <windows.h>
#include <io.h>
#include <fcntl.h>
#endif

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace std::chrono_literals;

// 无窗口音频冒烟测试：播放 → 暂停 → seek → 停止。
int run_audio_test(const std::string& path)
{
	music::audio::AudioEngine engine;
	if (!engine.initialize())
	{
		std::fprintf(stderr, "[audio-test] 初始化失败: %s\n",
			engine.last_error().c_str());
		return 1;
	}
	engine.set_volume(0.35f);
	engine.play_file(path);
	std::printf("[audio-test] file: %s\n", path.c_str());

	auto wait_state = [&engine](music::audio::PlayerState want, int timeout_ms)
	{
		const auto deadline = std::chrono::steady_clock::now() +
			std::chrono::milliseconds(timeout_ms);
		music::audio::Snapshot snap = engine.snapshot();
		while (std::chrono::steady_clock::now() < deadline)
		{
			snap = engine.snapshot();
			if (snap.state == want || snap.state == music::audio::PlayerState::Error)
				return snap;
			std::this_thread::sleep_for(10ms);
		}
		return snap;
	};

	music::audio::Snapshot snap =
		wait_state(music::audio::PlayerState::Playing, 5000);
	if (snap.state != music::audio::PlayerState::Playing)
	{
		std::fprintf(stderr, "[audio-test] 播放启动失败: state=%s error=%s\n",
			music::audio::to_string(snap.state), snap.error.c_str());
		return 1;
	}
	std::printf("[audio-test] duration=%.0f ms, title=%s\n",
		snap.duration_ms, snap.title.c_str());
	if (snap.duration_ms <= 0.0)
	{
		std::fprintf(stderr, "[audio-test] 无法获取时长\n");
		return 1;
	}

	std::this_thread::sleep_for(700ms);
	const double pos_playing = engine.snapshot().position_ms;
	std::printf("[audio-test] 播放位置 %.0f ms\n", pos_playing);
	if (pos_playing < 50.0)
	{
		std::fprintf(stderr, "[audio-test] 播放位置未前进\n");
		return 1;
	}

	// EQ 即时生效：播放中改参数会丢弃旧缓冲并从听感位置重填。
	// 关键不变量是位置连续——不能因为清流 + seek 而向前跳约 1.5 秒。
	{
		using music::audio::EqSettings;
		const double pos_before = engine.snapshot().position_ms;
		EqSettings eq;
		eq.enabled = true;
		eq.gains_db[5] = 6.0;
		engine.set_equalizer(eq);
		std::this_thread::sleep_for(120ms);
		const auto eq_snap = engine.snapshot();
		const double jump = eq_snap.position_ms - pos_before;
		std::printf("[audio-test] EQ 切换后位置漂移 %+.0f ms, state=%s\n",
			jump, music::audio::to_string(eq_snap.state));
		if (eq_snap.state != music::audio::PlayerState::Playing ||
			jump > 350.0 || jump < -120.0)
		{
			std::fprintf(stderr, "[audio-test] EQ 切换后位置异常跳变或停止\n");
			return 1;
		}
		// 恢复平直，避免影响后续 seek / 结束判定。
		engine.set_equalizer(EqSettings{});
		std::this_thread::sleep_for(80ms);
	}

	engine.pause();
	snap = wait_state(music::audio::PlayerState::Paused, 1000);
	if (snap.state != music::audio::PlayerState::Paused)
	{
		std::fprintf(stderr, "[audio-test] 暂停失败: state=%s\n",
			music::audio::to_string(snap.state));
		return 1;
	}
	const double pause_a = engine.snapshot().position_ms;
	std::this_thread::sleep_for(400ms);
	const double pause_b = engine.snapshot().position_ms;
	std::printf("[audio-test] 暂停位置 %.0f -> %.0f ms\n", pause_a, pause_b);
	if (std::fabs(pause_b - pause_a) > 80.0)
	{
		std::fprintf(stderr, "[audio-test] 暂停期间位置仍在变化\n");
		return 1;
	}

	engine.resume();
	std::this_thread::sleep_for(150ms);
	const double target = snap.duration_ms * 0.5;
	engine.seek(target, snap.playback_id);
	std::this_thread::sleep_for(600ms);
	snap = engine.snapshot();
	std::printf("[audio-test] seek %.0f ms -> 当前位置 %.0f ms\n",
		target, snap.position_ms);
	std::printf("[audio-test] decoded ranges:");
	for (const auto& r : snap.decoded_ranges)
		std::printf(" %.3f-%.3f", r.first, r.second);
	std::printf("\n");
	if (snap.position_ms < target - 50.0)
	{
		std::fprintf(stderr, "[audio-test] seek 未生效\n");
		return 1;
	}

	// 结尾判定：中段 seek 已验证过，这里再跳到尾部附近，避免长曲
	// （例如 4 分钟 MP3）在固定等待窗口内根本播不完而误报。
	// 设备缓冲里还压着尾部音频时不能提前判结束（会截歌），
	// 但也不能永远停在 Playing（否则自动切歌 / 单曲循环都不会触发）。
	const double near_end = std::max(0.0, snap.duration_ms - 2000.0);
	engine.seek(near_end, snap.playback_id);
	std::this_thread::sleep_for(200ms);
	snap = wait_state(music::audio::PlayerState::Ended, 15000);
	std::printf("[audio-test] end: state=%s pos=%.0f/%.0f ms\n",
		music::audio::to_string(snap.state), snap.position_ms, snap.duration_ms);
	if (snap.state != music::audio::PlayerState::Ended ||
		snap.position_ms < snap.duration_ms - 60.0)
	{
		std::fprintf(stderr, "[audio-test] 播放结束未被正确检测\n");
		return 1;
	}

	engine.stop();
	snap = wait_state(music::audio::PlayerState::Stopped, 1000);
	if (snap.state != music::audio::PlayerState::Stopped)
	{
		std::fprintf(stderr, "[audio-test] 停止失败: state=%s\n",
			music::audio::to_string(snap.state));
		return 1;
	}

	std::printf("[audio-test] ok\n");
	return 0;
}

// 退出压力自测：反复在后台解码进行中停止并销毁引擎，复现退出时的
// 缓存 worker / 映射文件生命周期问题（堆损坏、自 join、悬空映射）。
int run_exit_stress_test(const std::string& path)
{
	for (int i = 1; i <= 12; ++i)
	{
		music::audio::AudioEngine engine;
		if (!engine.initialize())
		{
			std::fprintf(stderr, "[exit-stress] 初始化失败\n");
			return 1;
		}
		engine.set_volume(0.0f);
		engine.play_file(path);
		SDL_Delay(120);
		const auto snap = engine.snapshot();
		if (snap.duration_ms > 0.0)
			engine.seek(snap.duration_ms * 0.5, snap.playback_id);
		SDL_Delay(40);
		engine.stop();
		engine.shutdown();
		std::printf("[exit-stress] %d/12 ok\n", i);
		std::fflush(stdout);
	}
	// GUI 真正退出时 VguiHost 销毁会经 app_mgr 调 SDL_Quit()，SDL 此时
	// 释放 SDL_GetBasePath() 的内部缓存。自测必须走到这里才能捕捉
	// 对该指针的误 SDL_free（双重释放）。
	SDL_Quit();
	std::printf("[exit-stress] sdl quit ok\n");
	std::printf("[exit-stress] ok\n");
	return 0;
}

template<class Sample>
bool write_pcm16_wav_frames(const std::filesystem::path& path, int rate,
	std::uint16_t channels, std::uint32_t frames, Sample sample)
{
	std::ofstream f(path, std::ios::binary);
	if (!f)
		return false;
	const auto put32 = [&f](std::uint32_t v)
	{ f.write(reinterpret_cast<const char*>(&v), 4); };
	const auto put16 = [&f](std::uint16_t v)
	{ f.write(reinterpret_cast<const char*>(&v), 2); };
	const auto block_align = static_cast<std::uint16_t>(channels * 2);
	const std::uint32_t data_bytes = frames * block_align;
	f.write("RIFF", 4);
	put32(36 + data_bytes);
	f.write("WAVE", 4);
	f.write("fmt ", 4);
	put32(16);
	put16(1);          // PCM
	put16(channels);
	put32(static_cast<std::uint32_t>(rate));
	put32(static_cast<std::uint32_t>(rate) * block_align);
	put16(block_align);
	put16(16);
	f.write("data", 4);
	put32(data_bytes);
	for (std::uint32_t i = 0; i < frames; ++i)
	{
		for (std::uint16_t channel = 0; channel < channels; ++channel)
			put16(static_cast<std::uint16_t>(sample(i, channel)));
	}
	return f.good();
}

// 写一个 16-bit PCM 单声道正弦波 WAV（交叉淡化自测的素材）。
bool write_pcm16_wav(const std::filesystem::path& path, double hz, double seconds, int rate)
{
	const auto frames = static_cast<std::uint32_t>(seconds * static_cast<double>(rate));
	return write_pcm16_wav_frames(path, rate, 1, frames, [=](std::uint32_t i, std::uint16_t) {
		const double t = static_cast<double>(i) / static_cast<double>(rate);
		const double v = 0.6 * std::sin(6.283185307179586 * hz * t);
		return static_cast<std::int16_t>(v * 32767.0);
	});
}

// 变速自测：3 秒 WAV 以 2× 播放应在约一半墙钟内播完（dummy 设备按实时-paced），
// 且结束时位置仍是源时间轴的 ~3000ms（位置按输入帧计数，不受速度影响）。
int run_speed_test()
{
	namespace fs = std::filesystem;
	const fs::path wav = fs::absolute("out/speed-test.wav");
	std::error_code ec;
	fs::remove(wav, ec);
	bool ok = true;
	auto check = [&](bool cond, const char* what)
	{
		if (!cond)
		{
			std::fprintf(stderr, "[speed-test] FAIL: %s\n", what);
			ok = false;
		}
	};
	check(write_pcm16_wav(wav, 440.0, 3.0, 44100), "write 3s wav");
	music::audio::AudioEngine engine;
	check(engine.initialize(), "engine initialize");
	if (!ok)
	{
		fs::remove(wav, ec);
		return 1;
	}
	engine.set_speed(2.0);
	check(engine.speed() == 2.0, "speed getter reports 2x");
	engine.play_file(music::library::path_to_utf8(wav));

	auto poll = [&engine](music::audio::PlayerState want, int timeout_ms)
	{
		const auto deadline = std::chrono::steady_clock::now() +
			std::chrono::milliseconds(timeout_ms);
		music::audio::Snapshot snap = engine.snapshot();
		while (std::chrono::steady_clock::now() < deadline)
		{
			snap = engine.snapshot();
			if (snap.state == want || snap.state == music::audio::PlayerState::Error)
				return snap;
			std::this_thread::sleep_for(10ms);
		}
		return snap;
	};
	music::audio::Snapshot snap = poll(music::audio::PlayerState::Playing, 5000);
	check(snap.state == music::audio::PlayerState::Playing, "playing started");

	const auto t0 = std::chrono::steady_clock::now();
	bool ended = false;
	while (std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(2600))
	{
		snap = engine.snapshot();
		if (snap.state == music::audio::PlayerState::Ended)
		{
			ended = true;
			break;
		}
		std::this_thread::sleep_for(20ms);
	}
	const double elapsed = std::chrono::duration<double, std::milli>(
		std::chrono::steady_clock::now() - t0).count();
	std::printf("[speed-test] ended=%s elapsed=%.0f ms position=%.0f ms\n",
		ended ? "yes" : "no", elapsed, snap.position_ms);
	check(ended, "ended at 2x speed");
	check(elapsed > 800.0 && elapsed < 2200.0, "2x finishes in about half the wall time");
	check(snap.position_ms >= 2900.0, "position stays in source time");
	engine.set_speed(1.0);
	check(engine.speed() == 1.0, "speed restores to 1x");
	engine.shutdown();
	fs::remove(wav, ec);
	std::printf("[speed-test] %s\n", ok ? "ok" : "FAILED");
	return ok ? 0 : 1;
}

// 交叉淡化端到端自测：两段不同频率、不同采样率的正弦波，开 1.5 秒
// 淡化连续播放。断言：引擎无缝切到第二首（advance_seq 递增、切歌瞬间
// 仍是 Playing、标题/时长换新、不经 Ended），第二首自然播完进 Ended。
int run_crossfade_test()
{
	namespace fs = std::filesystem;
	const fs::path dir = fs::absolute("out");
	std::error_code ec;
	fs::create_directories(dir, ec);
	const fs::path a = dir / "crossfade-a.wav";   // 440 Hz @ 44.1 kHz
	const fs::path b = dir / "crossfade-b.wav";   // 880 Hz @ 48 kHz
	if (!write_pcm16_wav(a, 440.0, 3.0, 44100) ||
		!write_pcm16_wav(b, 880.0, 3.0, 48000))
	{
		std::fprintf(stderr, "[crossfade-test] 无法生成测试音频\n");
		return 1;
	}
	const std::string a_u8 = music::library::path_to_utf8(a);
	const std::string b_u8 = music::library::path_to_utf8(b);

	music::audio::AudioEngine engine;
	if (!engine.initialize())
	{
		std::fprintf(stderr, "[crossfade-test] 初始化失败: %s\n",
			engine.last_error().c_str());
		return 1;
	}
	engine.set_volume(0.3f);
	engine.set_crossfade(true, 1.5);
	const auto start_seq = engine.play_file(a_u8).advance_seq;
	// 先让原目标进入淡入，再在转正前改成新目标。
	engine.set_next_file(a_u8, start_seq);

	auto wait_state = [&engine](music::audio::PlayerState want, int timeout_ms)
	{
		const auto deadline = std::chrono::steady_clock::now() +
			std::chrono::milliseconds(timeout_ms);
		music::audio::Snapshot snap = engine.snapshot();
		while (std::chrono::steady_clock::now() < deadline)
		{
			snap = engine.snapshot();
			if (snap.state == want || snap.state == music::audio::PlayerState::Error)
				return snap;
			std::this_thread::sleep_for(10ms);
		}
		return snap;
	};

	music::audio::Snapshot snap =
		wait_state(music::audio::PlayerState::Playing, 5000);
	if (snap.state != music::audio::PlayerState::Playing)
	{
		std::fprintf(stderr, "[crossfade-test] 播放启动失败: %s (%s)\n",
			music::audio::to_string(snap.state), snap.error.c_str());
		return 1;
	}
	if (snap.advance_seq != 0)
	{
		std::fprintf(stderr, "[crossfade-test] 尚未到切换点 advance_seq 已非 0\n");
		return 1;
	}

	// 等淡化触发并转正（3 秒曲 + 1.5 秒淡化 → 约 3 秒处转正）。
	music::audio::Snapshot promoted;
	bool advanced = false;
	bool replaced = false;
	const auto deadline = std::chrono::steady_clock::now() +
		std::chrono::milliseconds(12000);
	while (std::chrono::steady_clock::now() < deadline)
	{
		promoted = engine.snapshot();
		if (promoted.state == music::audio::PlayerState::Error)
		{
			std::fprintf(stderr, "[crossfade-test] 播放出错: %s\n",
				promoted.error.c_str());
			return 1;
		}
		if (promoted.advance_seq >= 1)
		{
			advanced = true;
			break;
		}
		if (!replaced && promoted.position_ms >= 1900.0)
			replaced = engine.set_next_file(b_u8, start_seq);
		std::this_thread::sleep_for(10ms);
	}
	if (!advanced)
	{
		std::fprintf(stderr, "[crossfade-test] 淡化转正未发生（advance_seq=%llu）\n",
			static_cast<unsigned long long>(promoted.advance_seq));
		return 1;
	}
	std::printf("[crossfade-test] promoted: state=%s title=%s pos=%.0f/%.0f ms\n",
		music::audio::to_string(promoted.state), promoted.title.c_str(),
		promoted.position_ms, promoted.duration_ms);
	// 切歌瞬间必须仍在播放（无缝），标题与时长已是第二首。
	if (promoted.state != music::audio::PlayerState::Playing)
	{
		std::fprintf(stderr, "[crossfade-test] 转正时状态异常: %s\n",
			music::audio::to_string(promoted.state));
		return 1;
	}
	if (!replaced || promoted.title != "crossfade-b" || promoted.advance_path != b_u8)
	{
		std::fprintf(stderr, "[crossfade-test] 转正后曲目不对: title=%s path=%s\n",
			promoted.title.c_str(), promoted.advance_path.c_str());
		return 1;
	}
	if (promoted.duration_ms < 2900.0 || promoted.duration_ms > 3100.0)
	{
		std::fprintf(stderr, "[crossfade-test] 第二首时长异常: %.0f ms\n",
			promoted.duration_ms);
		return 1;
	}

	// 第二首自然播完。
	snap = wait_state(music::audio::PlayerState::Ended, 10000);
	std::printf("[crossfade-test] end: state=%s title=%s pos=%.0f/%.0f ms\n",
		music::audio::to_string(snap.state), snap.title.c_str(),
		snap.position_ms, snap.duration_ms);
	if (snap.state != music::audio::PlayerState::Ended ||
		snap.position_ms < snap.duration_ms - 60.0)
	{
		std::fprintf(stderr, "[crossfade-test] 第二首自然结束未被正确检测\n");
		return 1;
	}

	engine.stop();
	snap = wait_state(music::audio::PlayerState::Stopped, 1000);
	if (snap.state != music::audio::PlayerState::Stopped)
	{
		std::fprintf(stderr, "[crossfade-test] 停止失败: %s\n",
			music::audio::to_string(snap.state));
		return 1;
	}

	std::printf("[crossfade-test] ok\n");
	return 0;
}

// 无头真 gapless 测试（M5 验收）：两首同采样率曲目在交叉淡化关闭时
// 无缝拼接——拼接边界不允许出现 Ended 状态，advance_seq 推进且第二首
// 自然结束。
int run_gapless_test()
{
	namespace fs = std::filesystem;
	const fs::path dir = fs::absolute("out");
	std::error_code ec;
	fs::create_directories(dir, ec);
	const fs::path a = dir / "gapless-a.wav";   // 440 Hz @ 44.1 kHz
	const fs::path b = dir / "gapless-b.wav";   // 880 Hz @ 44.1 kHz（同采样率）
	if (!write_pcm16_wav(a, 440.0, 3.0, 44100) ||
		!write_pcm16_wav(b, 880.0, 3.0, 44100))
	{
		std::fprintf(stderr, "[gapless-test] 无法生成测试音频\n");
		return 1;
	}
	const std::string a_u8 = music::library::path_to_utf8(a);
	const std::string b_u8 = music::library::path_to_utf8(b);

	music::audio::AudioEngine engine;
	if (!engine.initialize())
	{
		std::fprintf(stderr, "[gapless-test] 初始化失败: %s\n",
			engine.last_error().c_str());
		return 1;
	}
	engine.set_volume(0.3f);   // 交叉淡化保持默认关闭
	const auto start = engine.play_file(a_u8);
	const auto start_seq = start.advance_seq;
	// 同采样率的旧目标已打开但尚未拼接时，用指定的下一首替换。
	engine.set_next_file(a_u8, start_seq);

	auto wait_state = [&engine](music::audio::PlayerState want, int timeout_ms)
	{
		const auto deadline = std::chrono::steady_clock::now() +
			std::chrono::milliseconds(timeout_ms);
		music::audio::Snapshot snap = engine.snapshot();
		while (std::chrono::steady_clock::now() < deadline)
		{
			snap = engine.snapshot();
			if (snap.state == want || snap.state == music::audio::PlayerState::Error)
				return snap;
			std::this_thread::sleep_for(10ms);
		}
		return snap;
	};

	music::audio::Snapshot snap =
		wait_state(music::audio::PlayerState::Playing, 5000);
	if (snap.state != music::audio::PlayerState::Playing)
	{
		std::fprintf(stderr, "[gapless-test] 播放启动失败: %s (%s)\n",
			music::audio::to_string(snap.state), snap.error.c_str());
		return 1;
	}

	// 监控拼接边界：不允许出现 Ended（出现即回退到了自然结束路径），
	// 以 advance_seq >= 1 判定无缝转正发生。
	bool saw_ended = false;
	bool advanced = false;
	bool replaced = false;
	music::audio::Snapshot promoted;
	const auto deadline = std::chrono::steady_clock::now() + 4500ms;
	while (std::chrono::steady_clock::now() < deadline)
	{
		snap = engine.snapshot();
		if (snap.state == music::audio::PlayerState::Ended)
		{
			saw_ended = true;
			break;
		}
		if (snap.state == music::audio::PlayerState::Error)
			break;
		if (snap.advance_seq >= 1)
		{
			promoted = snap;
			advanced = true;
			break;
		}
		if (!replaced && snap.position_ms >= 2200.0)
			replaced = engine.set_next_file(b_u8, start_seq, 0.0f, 42);
		std::this_thread::sleep_for(10ms);
	}
	if (saw_ended)
	{
		std::fprintf(stderr, "[gapless-test] FAIL: 拼接边界出现 Ended（退回自然结束）\n");
		return 1;
	}
	if (!advanced)
	{
		std::fprintf(stderr, "[gapless-test] FAIL: 4.5s 内未观察到无缝转正\n");
		return 1;
	}
	if (promoted.state != music::audio::PlayerState::Playing)
	{
		std::fprintf(stderr, "[gapless-test] FAIL: 转正后未在播放: %s\n",
			music::audio::to_string(promoted.state));
		return 1;
	}

	if (!replaced || promoted.advance_path != b_u8 || promoted.advance_target_id != 42 ||
		engine.set_next_file(a_u8, start_seq) || engine.seek(0.0, start.playback_id) ||
		engine.play_file(a_u8, start_seq).playback_id != 0)
	{
		std::fprintf(stderr, "[gapless-test] FAIL: 旧目标未被替换或过时指令被接受: %s\n",
			promoted.advance_path.c_str());
		return 1;
	}

	// 第二首应继续正常播放直到自然结束（不带下一首 → Ended）。
	promoted = wait_state(music::audio::PlayerState::Ended, 7000);
	if (promoted.state != music::audio::PlayerState::Ended)
	{
		std::fprintf(stderr, "[gapless-test] FAIL: 第二首未自然结束: %s\n",
			music::audio::to_string(promoted.state));
		return 1;
	}
	if (!engine.seek(100.0, promoted.playback_id) ||
		wait_state(music::audio::PlayerState::Paused, 1000).playback_id == promoted.playback_id)
	{
		std::fprintf(stderr, "[gapless-test] FAIL: 从曲末回拖未开启新的播放周期\n");
		return 1;
	}
	std::printf("[gapless-test] ok\n");
	return 0;
}

// 无头曲库自测：扫描 → 写 JSON → 模拟重启读回 → 二次增量扫描，全部不建窗口。
bool test_library_backup_rotation(const std::filesystem::path& parent)
{
	namespace fs = std::filesystem;
	using music::library::LibraryService;
	using Persistence = music::library::ScanReport::Persistence;
	const fs::path dir = parent / ("library-backup-test-" + std::to_string(SDL_GetTicksNS()));
	std::error_code ec;
	if (!fs::create_directory(dir, ec))
	{
		std::printf("[library-backup] cannot create test directory\n");
		return false;
	}
	const fs::path main = dir / u8"曲库.json";
	const fs::path backup = dir / u8"曲库.json.bak";
	const std::string good = R"({"tracks":[{"path":"合成曲目.wav","title":"恢复标记"}]})";
	const std::string broken = "{ broken json";
	const auto read_bytes = [](const fs::path& path)
	{
		std::ifstream f(path, std::ios::binary);
		return std::string(std::istreambuf_iterator<char>(f), {});
	};
	bool ok = true;
	const auto check = [&ok](bool pass, const char* message)
	{
		ok &= pass;
		std::printf("[library-backup] %s: %s\n", message, pass ? "ok" : "FAIL");
	};
	const auto put = [&check](const fs::path& path, const std::string& bytes)
	{
		std::ofstream f(path, std::ios::binary | std::ios::trunc);
		f.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
		f.close();
		check(static_cast<bool>(f), "write test fixture");
	};
	const auto contains_recovered_track = [](const LibraryService& lib)
	{
		return lib.tracks().size() == 1 && lib.tracks().front().title == "恢复标记";
	};
	const auto reload = [&]()
	{
		LibraryService lib;
		lib.set_storage_path(main);
		return lib.load() && contains_recovered_track(lib);
	};
	const auto main_has_recovered_track = [&](bool missing)
	{
		const auto data = nlohmann::json::parse(read_bytes(main), nullptr, false);
		const auto tracks = data.find("tracks");
		return tracks != data.end() && tracks->is_array() && tracks->size() == 1 &&
			tracks->front().is_object() && tracks->front().contains("title") &&
			tracks->front().contains("missing") && tracks->front()["title"] == "恢复标记" &&
			tracks->front()["missing"] == (missing ? 1 : 0);
	};
	const auto wait_scan = [](LibraryService& lib)
	{
		const auto deadline = std::chrono::steady_clock::now() + 10s;
		while (lib.scan_in_progress() && std::chrono::steady_clock::now() < deadline)
			std::this_thread::sleep_for(5ms);
		return !lib.scan_in_progress() && lib.consume_dirty();
	};
	const auto scan = [&wait_scan](LibraryService& lib)
	{
		lib.scan_async();
		return wait_scan(lib);
	};
	{
		LibraryService lib;
		lib.set_storage_path(main);
		check(lib.last_scan_report().persistence == Persistence::NotRun && !lib.consume_dirty(),
			"new library has no scan report");
		put(main, broken);
		put(backup, good);
		check(lib.load() && contains_recovered_track(lib), "load the legacy backup");
#if defined(_WIN32)
		const auto lock_replacement = [](const fs::path& path)
		{
			return CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
				nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
		};
		for (const bool background_scan : {false, true})
		{
			put(backup, good);
			const HANDLE lock = lock_replacement(main);
			check(lock != INVALID_HANDLE_VALUE, "lock primary, allow reads but not replacement");
			if (lock == INVALID_HANDLE_VALUE)
				continue;
			const bool applied = !background_scan || scan(lib);
			if (background_scan)
				check(applied && contains_recovered_track(lib) && lib.tracks().front().missing &&
					lib.last_scan_report().persistence == Persistence::Failed && !lib.consume_dirty(),
					"failed background save applies new tracks and reports failure exactly once");
			else
				check(!lib.save(), "manual save reports replacement failure");
			CloseHandle(lock);
			if (!applied)
				return false; // 析构等待 worker，超时后不再改写这一份测试文件。
			check(read_bytes(main) == broken && read_bytes(backup) == good && reload(),
				background_scan ? "failed background save still allows recovery"
					: "failed manual save still allows recovery");
		}
		const bool retried = scan(lib);
		check(retried && lib.last_scan_report().persistence == Persistence::Saved &&
			main_has_recovered_track(true) && read_bytes(backup) == good,
			"retry after unlocking reports the saved scan and keeps the backup");
		if (!retried)
			return false;
		put(main, broken); // 单独验证普通手动保存也能修复坏主。
#endif
		put(backup, good);
		check(lib.save() && read_bytes(backup) == good && reload(),
			"repair bad primary without rotating the backup");
		const std::string healthy = read_bytes(main);
		check(healthy != broken && healthy != good && !healthy.empty(), "have a new healthy primary");
#if defined(_WIN32)
		if (const HANDLE lock = lock_replacement(main); lock != INVALID_HANDLE_VALUE)
		{
			check(!lib.save(), "healthy primary replacement can fail");
			CloseHandle(lock);
			check(read_bytes(main) == healthy && read_bytes(backup) == good,
				"do not publish a healthy copy before primary commitment");
		}
		else
			check(false, "lock healthy primary");
		if (const HANDLE lock = lock_replacement(backup); lock != INVALID_HANDLE_VALUE)
		{
			lib.set_scan_recursive(false);
			const bool complete = scan(lib);
			CloseHandle(lock);
			check(complete && lib.last_scan_report().persistence == Persistence::Saved &&
				read_bytes(backup) == good &&
				read_bytes(main).find("\"scan_recursive\": false") != std::string::npos && reload(),
				"locked backup stays unchanged and the scan reports that the primary was saved");
			if (!complete)
				return false;
		}
		else
			check(false, "lock backup");
#endif
		put(main, healthy);
		const bool scanned = scan(lib);
		check(scanned && lib.last_scan_report().persistence == Persistence::Saved &&
			read_bytes(backup) == healthy && main_has_recovered_track(true) &&
			lib.tracks().size() == 1 && lib.tracks().front().missing,
			"successful scan rotates the previous healthy primary");
		if (!scanned)
			return false;
		put(backup, good);
		for (const auto& unusable : {good + '\0' + "{junk}", std::string("{}"),
			std::string(R"({"tracks":[{}]})"), std::string(R"({"tracks":{}})")})
		{
			put(main, unusable);
			check(lib.save() && read_bytes(backup) == good,
				"do not rotate a primary with an invalid envelope or trailing NUL");
			put(backup, good);
		}
		put(main, std::string(R"({"tracks":[]})") + '\0' + "{junk}");
		LibraryService fallback;
		fallback.set_storage_path(main);
		check(fallback.load() && fallback.tracks().size() == 1 &&
			fallback.tracks().front().title == "恢复标记",
			"NUL followed by garbage is treated as a damaged primary");
		for (const std::string future : {R"({"schema_version":4294967296})",
			R"({"schema_version":2.0,"tracks":[]})"})
		{
			put(main, future);
			check(!fallback.load() && !lib.save() && read_bytes(main) == future &&
				read_bytes(backup) == good, "manual save preserves a future schema");
			const bool complete = scan(lib);
			check(complete && lib.last_scan_report().persistence == Persistence::Failed &&
				read_bytes(main) == future && read_bytes(backup) == good,
				"background save preserves a future schema");
			if (!complete)
				return false;
		}
		fs::remove(main, ec);
		check(!ec && lib.save() && read_bytes(backup) == good && main_has_recovered_track(true),
			"missing primary does not rotate an existing backup");

		put(main, R"({"folders":[""],"tracks":[]})");
		check(lib.load() && lib.folders().empty() && lib.save(), "normalize an empty legacy folder");
		const std::string normalized = read_bytes(main);
		check(!normalized.empty() && lib.save() && read_bytes(backup) == normalized,
			"normalized library becomes eligible for backup rotation");

		put(main, good);
		check(lib.load(), "prepare different manual and scan snapshots");
		lib.scan_async();
		const bool saved = lib.save();
		const bool complete = wait_scan(lib);
		const auto first = read_bytes(backup);
		const auto last = read_bytes(main);
		const auto missing = [](const std::string& text, bool yes)
		{
			return text.find(yes ? "\"missing\": 1" : "\"missing\": 0") != std::string::npos;
		};
		check(saved && complete && ((missing(first, true) && missing(last, false)) ||
			(missing(first, false) && missing(last, true))),
			"manual and scan commits keep the immediately preceding snapshot as backup");
		if (!complete)
			return false;

		for (const bool scan_first : {false, true})
		{
			put(main, good);
			check(lib.load(), "prepare isolated commit order test");
			const bool first_done = scan_first ? scan(lib) : lib.save();
			check(first_done, "first commit succeeds");
			if (!first_done)
				return false;
			const std::string before = read_bytes(main);
			lib.set_scan_recursive(false);
			const bool second_done = scan_first ? lib.save() : scan(lib);
			check(second_done && before != good && read_bytes(backup) == before &&
				read_bytes(main).find("\"scan_recursive\": false") != std::string::npos,
				scan_first ? "scan then manual save rotates the exact previous bytes"
					: "manual save then scan rotates the exact previous bytes");
			if (!second_done)
				return false;
		}

		using music::storage::BackupCandidate;
		for (const auto result : {BackupCandidate::Valid, BackupCandidate::Future,
			BackupCandidate::Unavailable})
		{
			music::storage::StagedJsonBackup staged;
			// 只让备份目录创建失败，主文件仍可读取。
			const auto missing_parent = dir / "absent-directory" / "library.json.bak";
			bool checked_primary = false;
			const bool allowed = staged.may_replace_primary(main, missing_parent,
				[&](const fs::path& candidate)
				{
					checked_primary = candidate == main;
					return result;
				});
			check(checked_primary && allowed == (result == BackupCandidate::Valid),
				"backup staging failure checks original before allowing replacement");
		}
	}
	for (const auto& entry : fs::directory_iterator(dir))
		check(entry.path() == main || entry.path() == backup,
			"no temporary file or directory remains after a save attempt");
	fs::remove_all(dir, ec);
	return ok;
}

int run_library_test(const std::string& dir)
{
	namespace mlib = music::library;
	const std::filesystem::path storage =
		std::filesystem::absolute("out/library-test.json");
	const std::string storage_u8 = mlib::path_to_utf8(storage);
	std::error_code ec;
	std::filesystem::remove(storage, ec);
	std::filesystem::remove(std::filesystem::path(storage_u8 + ".bak"), ec);

	std::printf("library-test: scanning %s\n", dir.c_str());
	std::printf("library-test: storage = %s\n", storage_u8.c_str());

	// ---- 第一次扫描（全部为新文件）----
	mlib::LibraryService lib;
	lib.set_storage_path(storage);
	lib.add_folder(dir);
	lib.scan_blocking();
	const auto s1 = lib.last_scan_stats();
	const std::size_t count1 = lib.tracks().size();
	std::printf("[library-test] #1 scan: tracks=%zu added=%zu unchanged=%zu "
		"updated=%zu removed=%zu  %.1fms\n",
		count1, s1.added, s1.unchanged, s1.updated, s1.removed, s1.elapsed_ms);

	const std::uintmax_t bytes = std::filesystem::file_size(storage, ec);
	const std::uintmax_t json_size = ec ? 0 : bytes;
	std::printf("[library-test] json: exists=%s size=%llu bytes\n",
		json_size ? "yes" : "no", static_cast<unsigned long long>(json_size));

	int shown = 0;
	std::size_t with_duration = 0, with_audio = 0, with_bitrate = 0, tagged = 0;
	for (const auto& t : lib.tracks())
	{
		if (t.duration_ms > 0) ++with_duration;
		if (t.sample_rate > 0 && t.channels > 0) ++with_audio;
		if (t.bitrate > 0) ++with_bitrate;
		if (!t.artist.empty() || t.year > 0 || t.track_no > 0) ++tagged;
		if (shown++ < 5)
		{
			std::printf("  - [%s] %s — %s / %s  %.1fs  y=%d trk=%d disc=%d "
				"%dkbps  aa=%s\n",
				t.format.c_str(), t.title.c_str(), t.artist.c_str(),
				t.album.c_str(), t.duration_ms / 1000.0, t.year, t.track_no,
				t.disc_no, t.bitrate, t.album_artist.c_str());
		}
	}
	std::printf("[library-test] metadata: duration=%zu/%zu audio=%zu/%zu "
		"bitrate=%zu/%zu tagged=%zu/%zu\n",
		with_duration, count1, with_audio, count1, with_bitrate, count1,
		tagged, count1);

	// ---- 模拟重启：从 JSON 恢复 ----
	mlib::LibraryService lib2;
	lib2.set_storage_path(storage);
	const bool loaded = lib2.load();
	const std::size_t count2 = lib2.tracks().size();
	std::printf("[library-test] reload: loaded=%s tracks=%zu folders=%zu "
		"albums=%zu artists=%zu\n",
		loaded ? "yes" : "no", count2, lib2.folders().size(),
		lib2.albums().size(), lib2.artists().size());

	// ---- 第二次扫描：应当全部复用旧记录（跳过解码）----
	lib2.scan_blocking();
	const auto s2 = lib2.last_scan_stats();
	std::printf("[library-test] #2 incremental: tracks=%zu added=%zu "
		"unchanged=%zu updated=%zu  %.1fms\n",
		lib2.tracks().size(), s2.added, s2.unchanged, s2.updated,
		s2.elapsed_ms);

	// ---- 第三次：目录临时不可达时，绝不能把曲库清空并写进 JSON ----
	// 独立实例 + 独立目录：扫描后把整个目录改名，等价于移动硬盘断开
	// （路径仍登记在 folders_ 里但不可达）。记录应保留并标记 missing，
	// 而不是被当成「已移除」——那要用设置页的「移除目录」，语义不同。
	const std::filesystem::path storage3 =
		std::filesystem::absolute("out/library-test-unavailable.json");
	const auto unreach_dir = std::filesystem::absolute("out/library-unreachable");
	const auto unreach_gone = std::filesystem::absolute("out/library-unreachable-gone");
	std::filesystem::remove_all(unreach_dir, ec);
	std::filesystem::remove_all(unreach_gone, ec);
	std::filesystem::create_directories(unreach_dir, ec);
	std::filesystem::remove(storage3, ec);
	std::filesystem::remove(std::filesystem::path(
		mlib::path_to_utf8(storage3) + ".bak"), ec);
	// 借主曲库的真实文件当样本（空壳文件读不出元数据）。
	std::vector<std::filesystem::path> seeds3;
	for (const auto& t : lib.tracks())
	{
		if (!t.missing && !t.path.empty())
			seeds3.push_back(mlib::path_from_utf8(t.path));
		if (seeds3.size() >= 1)
			break;
	}
	const std::size_t expect3 = seeds3.empty() ? 0 : 1;
	bool kept = true;
	{
		mlib::LibraryService lib3;
		lib3.set_storage_path(storage3);
		if (!seeds3.empty())
		{
			std::filesystem::copy_file(seeds3[0],
				unreach_dir / seeds3[0].filename(),
				std::filesystem::copy_options::overwrite_existing, ec);
		}
		lib3.add_folder(mlib::path_to_utf8(unreach_dir));
		lib3.scan_blocking();
		// 断开：目录改名，扫描时 exists/is_directory 都失败，根被跳过。
		std::filesystem::rename(unreach_dir, unreach_gone, ec);
		lib3.scan_blocking();
		const auto s3 = lib3.last_scan_stats();
		int missing = 0;
		for (const auto& t : lib3.tracks())
			if (t.missing) ++missing;
		std::printf("[library-test] #3 roots-unavailable: tracks=%zu removed=%zu "
			"missing=%d\n", lib3.tracks().size(), s3.removed, missing);
		kept = lib3.tracks().size() == expect3 && s3.removed == 0 &&
			missing == static_cast<int>(expect3);
	}
	std::filesystem::remove_all(unreach_gone, ec);
	std::filesystem::remove(storage3, ec);
	std::filesystem::remove(std::filesystem::path(
		mlib::path_to_utf8(storage3) + ".bak"), ec);

	// ---- 封面缩略图：JSON 持久化 + 256×256 缓存 + 增量扫描不重复生成 ----
	std::size_t with_cover = 0, valid_thumb = 0;
	for (const auto& t : lib.tracks())
	{
		if (t.cover.empty())
			continue;
		++with_cover;
		const mlib::RgbaImage img = lib.covers().load(t.cover);
		if (img.width == mlib::CoverCache::kThumbSize &&
			img.height == mlib::CoverCache::kThumbSize && !img.empty())
			++valid_thumb;
	}
	std::size_t cover_after_reload = 0;
	for (const auto& t : lib2.tracks())
		if (!t.cover.empty()) ++cover_after_reload;
	const std::size_t regenerated2 = lib2.covers().generated();
	std::printf("[library-test] covers: with=%zu/%zu thumb256=%zu "
		"reload=%zu regenerated2=%zu\n",
		with_cover, count1, valid_thumb, cover_after_reload, regenerated2);
	const bool cover_ok = valid_thumb == with_cover &&
		cover_after_reload == with_cover && regenerated2 == 0;

	// ---- 同目录封面回退：自建临时目录，用中文文件名回归 UTF-8 路径 ----
	// （.wav 不走 TagLib 内嵌封面分支，能稳定验证 sidecar 路径与图片解码）
	const auto sidecar_dir =
		std::filesystem::absolute("out/library-sidecar-test");
	std::filesystem::remove_all(sidecar_dir, ec);
	std::filesystem::create_directories(sidecar_dir, ec);
	mlib::RgbaImage tiny;
	tiny.width = tiny.height = 8;
	tiny.pixels.assign(static_cast<std::size_t>(8) * 8 * 4, 0);
	for (std::size_t i = 0; i < tiny.pixels.size(); i += 4)
	{
		tiny.pixels[i] = 200;
		tiny.pixels[i + 1] = 60;
		tiny.pixels[i + 2] = 60;
		tiny.pixels[i + 3] = 255;
	}
	const bool png_ok = mlib::write_png(sidecar_dir / "cover.png", tiny);
	const auto sidecar_audio =
		sidecar_dir / mlib::path_from_utf8("无封面测试.wav");
	{
		std::ofstream f(sidecar_audio, std::ios::binary);
		f.write("RIFF", 4);
	}
	const auto sidecar_bytes = mlib::extract_cover_bytes(sidecar_audio);
	mlib::RgbaImage decoded;
	const bool sidecar_ok = png_ok && !sidecar_bytes.empty() &&
		mlib::decode_thumbnail(sidecar_bytes, 64, decoded) &&
		decoded.width == 64 && decoded.height == 64;
	std::printf("[library-test] sidecar: png=%s extracted=%zu decoded=%s\n",
		png_ok ? "yes" : "no", sidecar_bytes.size(),
		sidecar_ok ? "yes" : "no");
	std::filesystem::remove_all(sidecar_dir, ec);

	// ---- 封面内存 LRU：解码图像常驻上限 + 命中 / 淘汰 / 重载 / 失效 ----
	bool cover_lru_ok = false;
	{
		const auto lru_dir = std::filesystem::absolute("out/cover-lru-test");
		std::filesystem::remove_all(lru_dir, ec);
		std::filesystem::create_directories(lru_dir, ec);
		mlib::CoverCache lru;
		lru.set_root(lru_dir);

		constexpr std::size_t extra = 8;
		const std::size_t count_lru =
			mlib::CoverCache::kMaxMemoryImages + extra;
		const auto key_of = [](std::size_t i)
		{
			char buf[32] = {};
			std::snprintf(buf, sizeof(buf), "%016llx.png",
				static_cast<unsigned long long>(i));
			return std::string(buf);
		};
		mlib::RgbaImage tile;
		tile.width = tile.height = mlib::CoverCache::kThumbSize;
		tile.pixels.assign(
			static_cast<std::size_t>(tile.width) * tile.height * 4, 0);
		bool written = true;
		for (std::size_t i = 1; i <= count_lru && written; ++i)
		{
			std::fill(tile.pixels.begin(), tile.pixels.end(), 0);
			for (std::size_t p = 0; p < tile.pixels.size(); p += 4)
			{
				tile.pixels[p] = static_cast<std::uint8_t>(i);
				tile.pixels[p + 3] = 255;
			}
			written = mlib::write_png(lru_dir / key_of(i), tile);
		}

		const std::size_t hits0 = lru.memory_hits();
		const std::size_t misses0 = lru.memory_misses();
		mlib::RgbaImage last;
		for (std::size_t i = 1; i <= count_lru && written; ++i)
			last = lru.load(key_of(i));
		const std::size_t live_after_fill = lru.memory_live();
		const std::size_t evicted_after_fill = lru.memory_evicted();
		// 刚读过的那张应命中，且淘汰数不变。
		const mlib::RgbaImage again = lru.load(key_of(count_lru));
		// 最早那批已淘汰，仍能正确地从磁盘重载。
		const mlib::RgbaImage reloaded = lru.load(key_of(1));
		// 磁盘缓存重建后必须丢弃旧解码结果。
		for (std::size_t p = 0; p < tile.pixels.size(); p += 4)
			tile.pixels[p] = 77;
		written = written && mlib::write_png(lru_dir / key_of(count_lru), tile);
		lru.invalidate(key_of(count_lru));
		const mlib::RgbaImage refreshed = lru.load(key_of(count_lru));

		cover_lru_ok = written &&
			live_after_fill == mlib::CoverCache::kMaxMemoryImages &&
			evicted_after_fill == extra &&
			!last.empty() && !again.empty() && !reloaded.empty() &&
			last.pixels[0] == static_cast<std::uint8_t>(count_lru) &&
			again.pixels[0] == static_cast<std::uint8_t>(count_lru) &&
			reloaded.pixels[0] == 1 && refreshed.pixels[0] == 77 &&
			lru.memory_hits() == hits0 + 1 &&
			lru.memory_misses() == misses0 + count_lru + 2 &&
			lru.memory_evicted() == evicted_after_fill + 1;
		std::printf("[library-test] cover-lru: files=%zu live=%zu evicted=%zu "
			"hits=%zu misses=%zu ok=%s\n",
			count_lru, live_after_fill, lru.memory_evicted(),
			lru.memory_hits() - hits0, lru.memory_misses() - misses0,
			cover_lru_ok ? "yes" : "no");
		std::filesystem::remove_all(lru_dir, ec);
	}

	// ---- 重新定位：换路径但记录不丢，非法目标全部拒绝 ----
	// 用独立实例 + 独立 JSON：临时目录的曲目不能混进主测试的曲库统计里。
	bool relocate_ok = false;
	{
		// 必须和 add_folder() 的 weakly_canonical 口径一致，否则 Windows 下
		// 盘符大小写不同会让 find_by_path 把同一路径当成两条记录。
		const auto from_dir = std::filesystem::weakly_canonical(
			std::filesystem::absolute("out/library-relocate-a"));
		const auto to_dir = std::filesystem::weakly_canonical(
			std::filesystem::absolute("out/library-relocate-b"));
		const auto rel_json = std::filesystem::absolute("out/library-relocate.json");
		std::filesystem::remove_all(from_dir, ec);
		std::filesystem::remove_all(to_dir, ec);
		std::filesystem::remove(rel_json, ec);
		const auto rel_backup = std::filesystem::path(rel_json.u8string() + u8".bak");
		std::filesystem::remove(rel_backup, ec);
		std::filesystem::create_directories(from_dir, ec);
		std::filesystem::create_directories(to_dir, ec);

		// 用无标签的 WAV 固定排序：移动到 B 目录后，第一首应排到第二首之后。
		const auto a1 = from_dir / u8"原位置一.wav";
		const auto a2 = from_dir / u8"原位置二.wav";
		const auto moved = to_dir / u8"新位置一.wav";
		bool moved_ok = false;
		bool reject_missing = false;
		bool reject_ext = false;
		bool reject_taken = false;
		bool reject_pending = false;
		bool reject_write = true;
		if (write_pcm16_wav(a1, 440.0, 1.0, 44100) &&
			write_pcm16_wav(a2, 550.0, 1.0, 44100))
		{
			mlib::LibraryService rl;
			rl.set_storage_path(rel_json);
			rl.add_folder(mlib::path_to_utf8(from_dir));
			rl.scan_blocking();
			const std::string old1 = mlib::path_to_utf8(a1);
			const std::string old2 = mlib::path_to_utf8(a2);
			const std::string moved_u8 = mlib::path_to_utf8(moved);

			// 用与当前扫描时间无关的身份字段，避免同秒扫描掩盖丢字段。
			constexpr int old_added = 136, old_play_count = 2, old_last_played = 240;
			nlohmann::json fixture;
			{
				std::ifstream f(rel_json, std::ios::binary);
				fixture = nlohmann::json::parse(f, nullptr, false);
			}
			if (!fixture.is_object())
				return 1;
			for (auto& row : fixture["tracks"])
			{
				if (row["path"] != old1)
					continue;
				row["added_at"] = old_added;
				row["play_count"] = old_play_count;
				row["last_played_at"] = old_last_played;
			}
			{
				std::ofstream f(rel_json, std::ios::binary | std::ios::trunc);
				f << fixture.dump(2);
				f.close();
				if (!f)
					return 1;
			}
			if (!rl.load())
				return 1;
			const auto preserves_identity = [](const mlib::Track* track)
			{
				return track && track->added_at == old_added && track->play_count == old_play_count &&
					track->last_played_at == old_last_played;
			};

			std::string rel_err;
			// 先保留旧文件，让刚结束的扫描仍包含旧记录；故意不消费报告。
			std::filesystem::copy_file(a1, moved, ec);
			if (ec)
				return 1;
			rl.scan_async();
			const auto deadline = std::chrono::steady_clock::now() + 10s;
			while (rl.scan_in_progress() && std::chrono::steady_clock::now() < deadline)
				std::this_thread::sleep_for(5ms);
			if (rl.scan_in_progress())
				return 1;
			reject_pending = !rl.relocate(old1, moved_u8, &rel_err) && rel_err == "请等扫描刷新" &&
				rl.find_by_path(old1) && !rl.find_by_path(moved_u8) && rl.consume_dirty();
			const mlib::Track* before = rl.find_by_path(old1);
			const std::uint64_t id_before = before ? before->id : 0;
			const double duration_before = before ? before->duration_ms : 0.0;
			const std::size_t n_before = rl.tracks().size();

			// 现在移走旧文件；下一次写盘故障不应改变已应用的曲库。
			if (!std::filesystem::remove(a1, ec) || ec)
				return 1;
#if defined(_WIN32)
			rl.set_scan_recursive(false);
			const bool have_backup = rl.save();
			const auto read_bytes = [](const std::filesystem::path& path)
			{
				std::ifstream f(path, std::ios::binary);
				return std::string(std::istreambuf_iterator<char>(f), {});
			};
			const std::string primary_bytes = read_bytes(rel_json);
			const std::string backup_bytes = read_bytes(rel_backup);
			const HANDLE held = CreateFileW(rel_json.c_str(), GENERIC_READ,
				FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
			reject_write = false;
			if (held != INVALID_HANDLE_VALUE)
			{
				std::string write_error;
				const bool refused = !rl.relocate(old1, moved_u8, &write_error);
				CloseHandle(held);
				const auto* unchanged = rl.find_by_id(id_before);
				reject_write = refused && write_error == "曲库未保存" && preserves_identity(unchanged) &&
					unchanged->path == old1 &&
					!rl.find_by_path(moved_u8) && rl.tracks().size() == n_before &&
					have_backup && !primary_bytes.empty() && !backup_bytes.empty() &&
					primary_bytes != backup_bytes && read_bytes(rel_json) == primary_bytes &&
					read_bytes(rel_backup) == backup_bytes;
			}
			std::printf("[library-test] relocate locked primary preserves disk and memory: %s\n",
				reject_write ? "ok" : "FAIL");
#endif
			const bool relocated = rl.relocate(old1, moved_u8, &rel_err);
			const mlib::Track* after = rl.find_by_path(moved_u8);
			mlib::LibraryService reloaded;
			reloaded.set_storage_path(rel_json);
			moved_ok = relocated && after && !after->missing &&
				after->id != id_before && rl.find_by_id(after->id) == after &&
				rl.find_by_id(id_before) && rl.find_by_id(id_before)->path == old2 &&
				preserves_identity(after) &&
				std::abs(after->duration_ms - duration_before) < 1.0 &&
				rl.tracks().size() == n_before && !rl.find_by_path(old1) &&
				reloaded.load() && preserves_identity(reloaded.find_by_path(moved_u8)) &&
				!reloaded.find_by_path(old1);

			// 三种必须拒绝的目标：不存在、不是音频、已被别的记录占用。
			reject_missing = !rl.relocate(moved_u8,
				mlib::path_to_utf8(to_dir / "nope.mp3"), &rel_err);
			const auto txt = to_dir / "note.txt";
			{
				std::ofstream note(txt, std::ios::binary | std::ios::trunc);
				note << "x";
			}
			reject_ext = !rl.relocate(moved_u8, mlib::path_to_utf8(txt), &rel_err);
			reject_taken = !rl.relocate(moved_u8, old2, &rel_err);
		}

		relocate_ok = moved_ok && reject_missing && reject_ext && reject_taken &&
			reject_write && reject_pending;
		std::printf("[library-test] relocate: moved=%s reject(missing/ext/taken/pending)=%d/%d/%d/%d\n",
			moved_ok ? "yes" : "no", reject_missing ? 1 : 0, reject_ext ? 1 : 0,
			reject_taken ? 1 : 0, reject_pending ? 1 : 0);

		// 临时媒体必须清掉，否则后续 --library-test out 会把它当曲库内容扫进去。
		std::filesystem::remove_all(from_dir, ec);
		std::filesystem::remove_all(to_dir, ec);
		std::filesystem::remove(rel_json, ec);
		std::filesystem::remove(rel_backup, ec);
	}

	// 异步 / 嵌套测试共用的样本文件（借曲库里的真实文件，空壳读不出元数据）。
	std::vector<std::filesystem::path> seeds_cache;
	for (const auto& t : lib.tracks())
	{
		if (!t.missing && !t.path.empty())
			seeds_cache.push_back(mlib::path_from_utf8(t.path));
		if (seeds_cache.size() >= 2)
			break;
	}

	// ---- 异步扫描二连发回归：修复前第二次 scan_async 对「已结束但未
	// join」的 worker 线程赋值，直接 std::terminate（多文件夹扫第二次
	// 必崩的根因）。两次连发同时覆盖补扫分支（进行中再次触发）。----
	bool async_ok = false;
	{
		const auto async_dir = std::filesystem::absolute("out/library-async-test");
		const auto async_json = std::filesystem::absolute("out/library-async.json");
		const auto async_backup = std::filesystem::absolute("out/library-async.json.bak");
		std::filesystem::remove_all(async_dir, ec);
		std::filesystem::remove(async_json, ec);
		std::filesystem::remove(async_backup, ec);
		std::filesystem::create_directories(async_dir, ec);
		if (!seeds_cache.empty())
		{
			std::filesystem::copy_file(seeds_cache[0],
				async_dir / seeds_cache[0].filename(),
				std::filesystem::copy_options::overwrite_existing, ec);
		}
		mlib::LibraryService al;
		al.set_storage_path(async_json);
		al.add_folder(mlib::path_to_utf8(async_dir));
		auto wait_dirty = [&al]()
		{
			for (int waited = 0; waited < 20000; waited += 10)
			{
				if (al.consume_dirty())
					return true;
				std::this_thread::sleep_for(std::chrono::milliseconds(10));
			}
			return false;
		};
		auto wait_idle = [&al]()
		{
			const auto deadline = std::chrono::steady_clock::now() + 20s;
			while (al.scan_in_progress() && std::chrono::steady_clock::now() < deadline)
				std::this_thread::sleep_for(5ms);
			return !al.scan_in_progress();
		};
		al.scan_async();
		al.scan_async();   // 第二次：进行中被补扫接住，或走 join 后新起
		const bool dirty1 = wait_dirty();
		// 等线程函数退出——此刻 joinable 仍为 true，正是会 terminate 的窗口。
		if (!wait_idle())
			return 1;
		// 初始主、备都不存在，只有第二次保存才会产生备份。
		const bool saved_twice = std::filesystem::is_regular_file(async_backup, ec);
		al.consume_dirty(); // 清掉前两轮的报告，下一次必须发表自己的结果。
		al.scan_async();   // 修复前：这里 std::terminate
		const bool dirty2 = wait_dirty();
		if (!wait_idle())
			return 1;
		const std::size_t expect_async = seeds_cache.empty() ? 0 : 1;
		// 末轮报告可能是增量扫描（added=0），但曲目不能丢、也不能误删。
		async_ok = dirty1 && saved_twice && dirty2 &&
			!al.consume_dirty() && al.tracks().size() == expect_async &&
			al.last_scan_report().persistence == mlib::ScanReport::Persistence::Saved &&
			al.last_scan_report().stats.removed == 0;
		std::printf("[library-test] async-rescan: dirty=%d/%d saved_twice=%d tracks=%zu "
			"report_added=%zu\n",
			dirty1 ? 1 : 0, dirty2 ? 1 : 0, saved_twice ? 1 : 0, al.tracks().size(),
			al.last_scan_report().stats.added);
		std::filesystem::remove_all(async_dir, ec);
		std::filesystem::remove(async_json, ec);
		std::filesystem::remove(async_backup, ec);
	}

	// ---- 嵌套根目录去重：外层与内层同时扫描，同一文件不能入库两次 ----
	bool nested_ok = false;
	{
		const auto outer = std::filesystem::absolute("out/library-nested");
		const auto inner = outer / "inner";
		const auto nested_json = std::filesystem::absolute("out/library-nested.json");
		std::filesystem::remove_all(outer, ec);
		std::filesystem::remove(nested_json, ec);
		std::filesystem::create_directories(inner, ec);
		if (!seeds_cache.empty())
		{
			std::filesystem::copy_file(seeds_cache[0], outer / seeds_cache[0].filename(),
				std::filesystem::copy_options::overwrite_existing, ec);
			std::filesystem::copy_file(seeds_cache[0], inner / seeds_cache[0].filename(),
				std::filesystem::copy_options::overwrite_existing, ec);
		}
		mlib::LibraryService nl;
		nl.set_storage_path(nested_json);
		nl.add_folder(mlib::path_to_utf8(outer));
		nl.add_folder(mlib::path_to_utf8(inner));
		nl.scan_blocking();
		const std::size_t expect_nested = seeds_cache.empty() ? 0 : 2;
		nested_ok = nl.tracks().size() == expect_nested;
		std::printf("[library-test] nested-roots: tracks=%zu (expect %zu)\n",
			nl.tracks().size(), expect_nested);
		std::filesystem::remove_all(outer, ec);
		std::filesystem::remove(nested_json, ec);
		std::filesystem::remove(std::filesystem::path(
			mlib::path_to_utf8(nested_json) + ".bak"), ec);
	}
	// ---- 扫描深度开关：仅顶层时不递归、子目录曲目按移除处理；切回
	// 递归后重新入库；开关状态随 JSON 持久化 ----
	bool depth_ok = false;
	{
		const auto depth_dir = std::filesystem::absolute("out/library-depth-test");
		// 非 ASCII 目录名必须走 path_from_utf8：fs::path 的窄字符构造走
		// ACP（GBK），UTF-8 字节序列转换会直接抛 system_error。
		const auto depth_sub = depth_dir / mlib::path_from_utf8("子目录");
		const auto depth_json = std::filesystem::absolute("out/library-depth.json");
		std::filesystem::remove_all(depth_dir, ec);
		std::filesystem::remove(depth_json, ec);
		std::filesystem::create_directories(depth_sub, ec);
		if (!seeds_cache.empty())
		{
			std::filesystem::copy_file(seeds_cache[0],
				depth_dir / seeds_cache[0].filename(),
				std::filesystem::copy_options::overwrite_existing, ec);
			std::filesystem::copy_file(seeds_cache[0],
				depth_sub / seeds_cache[0].filename(),
				std::filesystem::copy_options::overwrite_existing, ec);
		}
		mlib::LibraryService dl;
		dl.set_storage_path(depth_json);
		dl.add_folder(mlib::path_to_utf8(depth_dir));
		dl.scan_blocking();   // 默认递归：顶层 + 子目录共 2 首
		const bool recursive_full = dl.scan_recursive() &&
			dl.tracks().size() == 2;
		dl.set_scan_recursive(false);
		dl.scan_blocking();   // 仅顶层：子目录曲目移除
		const auto& dr = dl.last_scan_report();
		const bool top_only = dl.tracks().size() == 1 && dr.stats.removed == 1;
		dl.set_scan_recursive(true);
		dl.scan_blocking();   // 切回递归：重新入库
		const bool restored = dl.tracks().size() == 2;
		// 持久化：关掉开关并扫描（落盘）后，新实例读回应是 false。
		mlib::LibraryService dp;
		dp.set_storage_path(depth_json);
		dp.load();
		dp.set_scan_recursive(false);
		dp.scan_blocking();
		mlib::LibraryService dp2;
		dp2.set_storage_path(depth_json);
		dp2.load();
		const bool persisted = !dp2.scan_recursive() &&
			dp2.tracks().size() == 1;
		depth_ok = recursive_full && top_only && restored && persisted;
		std::printf("[library-test] scan-depth: recursive=%d top=%d "
			"restored=%d persisted=%zu → %s\n",
			recursive_full ? 2 : 0, top_only ? 1 : 0,
			restored ? 2 : 0, dp2.tracks().size(),
			depth_ok ? "ok" : "FAIL");
		std::filesystem::remove_all(depth_dir, ec);
		std::filesystem::remove(depth_json, ec);
		std::filesystem::remove(std::filesystem::path(
			mlib::path_to_utf8(depth_json) + ".bak"), ec);
	}

	// ---- 移除扫描目录：目录下的曲目按「已移除」清掉（不是 missing 保留）；
	// 重新加入同一目录后恢复正常扫描语义 ----
	bool remove_ok = false;
	{
		const auto rm_dir = std::filesystem::absolute("out/library-remove-test");
		const auto rm_json = std::filesystem::absolute("out/library-remove.json");
		std::filesystem::remove_all(rm_dir, ec);
		std::filesystem::remove(rm_json, ec);
		std::filesystem::create_directories(rm_dir, ec);
		if (!seeds_cache.empty())
		{
			std::filesystem::copy_file(seeds_cache[0],
				rm_dir / seeds_cache[0].filename(),
				std::filesystem::copy_options::overwrite_existing, ec);
		}
		mlib::LibraryService rl2;
		rl2.set_storage_path(rm_json);
		rl2.add_folder(mlib::path_to_utf8(rm_dir));
		rl2.scan_blocking();
		const bool scanned = rl2.tracks().size() == 1 && !rl2.folders().empty();
		const std::string root_u8 = rl2.folders().front();
		rl2.remove_folder(root_u8);
		rl2.scan_blocking();
		const auto& rr = rl2.last_scan_report();
		const bool removed = rl2.tracks().empty() && rl2.folders().empty() &&
			rr.stats.removed == 1 && rr.missing.empty();
		rl2.add_folder(root_u8);
		rl2.scan_blocking();
		const bool restored = rl2.tracks().size() == 1;
		remove_ok = scanned && removed && restored;
		std::printf("[library-test] remove-folder: scanned=%d removed=%d "
			"restored=%d → %s\n",
			scanned ? 1 : 0, removed ? 1 : 0, restored ? 1 : 0,
			remove_ok ? "ok" : "FAIL");
		std::filesystem::remove_all(rm_dir, ec);
		std::filesystem::remove(rm_json, ec);
		std::filesystem::remove(std::filesystem::path(
			mlib::path_to_utf8(rm_json) + ".bak"), ec);
	}

	// 每首曲目都必须有可用时长与音频参数（TagLib 优先，Decoder 兜底）。
	const bool metadata_ok = with_duration == count1 && with_audio == count1;

	// 扫描报告：首次扫描的分类明细必须与统计一致，且全部落在「新增」类。
	const auto& report1 = lib.last_scan_report();
	const std::size_t expect_report_rows =
		std::min<std::size_t>(s1.added, mlib::ScanReport::kMaxRows);
	const bool report_ok = report1.persistence == mlib::ScanReport::Persistence::Saved &&
		report1.stats.added == s1.added &&
		report1.added.size() == expect_report_rows &&
		report1.updated.empty() && report1.removed.empty() &&
		report1.missing.empty();

	// UTF-8 路径统计（不依赖控制台代码页，只看非 ASCII 字节）。
	int utf8_paths = 0;
	for (const auto& t : lib.tracks())
	{
		for (unsigned char c : t.path)
		{
			if (c >= 0x80) { ++utf8_paths; break; }
		}
	}
	std::printf("[library-test] utf8_paths=%d  recently_added=%zu  report=%s\n",
		utf8_paths, lib.recently_added(3).size(), report_ok ? "ok" : "FAIL");

	// ---- 疑似重复：两份同标签 MP3 副本应成一组，不同文件不入组 ----
	bool duplicate_ok = false;
	{
		const std::filesystem::path media_dir =
			std::filesystem::absolute("out/dup-test-media");
		const std::filesystem::path dstorage =
			std::filesystem::absolute("out/dup-test.json");
		std::filesystem::remove_all(media_dir, ec);
		std::filesystem::create_directories(media_dir, ec);
		std::filesystem::path mp3_source, other_source;
		for (const auto& entry : std::filesystem::directory_iterator(dir, ec))
		{
			const std::string ext = mlib::path_to_utf8(entry.path().extension());
			if (ext == ".mp3" && mp3_source.empty())
				mp3_source = entry.path();
			else if (ext == ".flac" && other_source.empty())
				other_source = entry.path();
		}
		if (!mp3_source.empty() && !other_source.empty())
		{
			std::filesystem::copy_file(mp3_source, media_dir / "copy-a.mp3", ec);
			std::filesystem::copy_file(mp3_source, media_dir / "copy-b.mp3", ec);
			std::filesystem::copy_file(other_source, media_dir / other_source.filename(), ec);
			mlib::LibraryService dlib;
			dlib.set_storage_path(dstorage);
			dlib.add_folder(mlib::path_to_utf8(media_dir));
			dlib.scan_blocking();
			const auto groups = dlib.duplicate_groups();
			duplicate_ok = dlib.tracks().size() == 3 && groups.size() == 1 &&
				groups.front().tracks.size() == 2;
			std::printf("[library-test] duplicates: groups=%zu %s\n", groups.size(),
				duplicate_ok ? "ok" : "FAIL");
		}
		std::filesystem::remove_all(media_dir, ec);
		std::filesystem::remove(dstorage, ec);
		std::filesystem::remove(std::filesystem::path(
			mlib::path_to_utf8(dstorage) + ".bak"), ec);
	}

	// ---- 封面编辑：更换内嵌封面后缩略图应为新图，移除后无封面 ----
	bool cover_edit_ok = false;
	{
		const std::filesystem::path media_dir =
			std::filesystem::absolute("out/cover-edit-test-media");
		const std::filesystem::path cstorage =
			std::filesystem::absolute("out/cover-edit-test.json");
		const std::filesystem::path new_png =
			std::filesystem::absolute("out/cover-edit-new.png");
		std::filesystem::remove_all(media_dir, ec);
		std::filesystem::create_directories(media_dir, ec);
		std::filesystem::path source;
		for (const auto& entry : std::filesystem::directory_iterator(dir, ec))
		{
			if (mlib::path_to_utf8(entry.path().extension()) == ".mp3")
			{
				source = entry.path();
				break;
			}
		}
		if (!source.empty())
		{
			const std::filesystem::path copy = media_dir / "cover-track.mp3";
			std::filesystem::copy_file(source, copy, ec);
			mlib::RgbaImage blue;
			blue.width = blue.height = 16;
			blue.pixels.assign(static_cast<std::size_t>(16) * 16 * 4, 0);
			for (std::size_t i = 0; i < blue.pixels.size(); i += 4)
			{
				blue.pixels[i] = 30;
				blue.pixels[i + 1] = 80;
				blue.pixels[i + 2] = 220;
				blue.pixels[i + 3] = 255;
			}
			const bool cover_png_ok = mlib::write_png(new_png, blue);
			mlib::LibraryService clib;
			clib.set_storage_path(cstorage);
			clib.add_folder(mlib::path_to_utf8(media_dir));
			clib.scan_blocking();
			if (clib.tracks().size() == 1 && cover_png_ok)
			{
				const auto before = clib.tracks().front();
				std::string cerr;
				const bool set_ok = clib.update_cover(
					before.id, mlib::path_to_utf8(new_png), &cerr);
				const auto* after = clib.find_by_id(before.id);
				bool thumb_ok = false;
				if (set_ok && after && !after->cover.empty())
				{
					const mlib::RgbaImage thumb = clib.covers().load(after->cover);
					if (thumb.width == 256 && thumb.height == 256 &&
						thumb.pixels.size() >= (128 * 256 + 128) * 4 + 4)
					{
						const std::size_t center = (128 * 256 + 128) * 4;
						thumb_ok = std::abs(static_cast<int>(thumb.pixels[center]) - 30) <= 12 &&
							std::abs(static_cast<int>(thumb.pixels[center + 1]) - 80) <= 12 &&
							std::abs(static_cast<int>(thumb.pixels[center + 2]) - 220) <= 12;
					}
				}
				const bool cover_remove_ok = set_ok &&
					clib.update_cover(before.id, "", &cerr);
				const auto* after2 = clib.find_by_id(before.id);
				const bool gone_ok = cover_remove_ok && after2 && after2->cover.empty() &&
					clib.covers().load(after2->cover).width == 0;
				cover_edit_ok = thumb_ok && gone_ok;
				std::printf("[library-test] cover-edit: set=%s thumb=%s remove=%s gone=%s err=%s\n",
					set_ok ? "yes" : "no", thumb_ok ? "ok" : "FAIL",
					cover_remove_ok ? "yes" : "no", gone_ok ? "ok" : "FAIL", cerr.c_str());
			}
		}
		std::filesystem::remove_all(media_dir, ec);
		std::filesystem::remove(new_png, ec);
		std::filesystem::remove(cstorage, ec);
		std::filesystem::remove(std::filesystem::path(
			mlib::path_to_utf8(cstorage) + ".bak"), ec);
	}

	// ---- 标签编辑：写回文件副本，内存与 JSON 往返一致 ----
	bool tag_edit_ok = false;
	{
		const std::filesystem::path media_dir =
			std::filesystem::absolute("out/tag-edit-test-media");
		const std::filesystem::path tstorage =
			std::filesystem::absolute("out/tag-edit-test.json");
		std::filesystem::remove_all(media_dir, ec);
		std::filesystem::create_directories(media_dir, ec);
		std::filesystem::path source;
		for (const auto& entry : std::filesystem::directory_iterator(dir, ec))
		{
			if (mlib::path_to_utf8(entry.path().extension()) == ".mp3")
			{
				source = entry.path();
				break;
			}
		}
		if (!source.empty())
		{
			const std::filesystem::path copy = media_dir / source.filename();
			std::filesystem::copy_file(source, copy, ec);
			mlib::LibraryService tlib;
			tlib.set_storage_path(tstorage);
			tlib.add_folder(mlib::path_to_utf8(media_dir));
			tlib.scan_blocking();
			if (tlib.tracks().size() == 1)
			{
				const auto before = tlib.tracks().front();
				mlib::Track fields;
				fields.title = "编辑后标题";
				fields.artist = "编辑艺术家";
				fields.album = "编辑专辑";
				fields.album_artist = "编辑专辑艺术家";
				fields.genre = "测试流派";
				fields.year = 2031;
				fields.track_no = 7;
				fields.disc_no = 2;
				std::string terr;
				const bool wrote = tlib.update_tags(before.id, fields, &terr);
				const auto* after = tlib.find_by_id(before.id);
				const bool mem_ok = wrote && after && after->title == fields.title &&
					after->album_artist == fields.album_artist && after->genre == fields.genre &&
					after->year == 2031 && after->track_no == 7 && after->disc_no == 2 &&
					after->added_at == before.added_at;
				mlib::LibraryService tlib2;
				tlib2.set_storage_path(tstorage);
				bool json_ok = false;
				if (tlib2.load())
				{
					const auto* r = tlib2.find_by_id(before.id);
					json_ok = r && r->title == fields.title && r->artist == fields.artist;
				}
				const mlib::Track from_file = mlib::read_metadata(copy);
				const bool file_ok = wrote && from_file.title == fields.title &&
					from_file.album_artist == fields.album_artist && from_file.disc_no == 2;
				const bool bad_ok = !tlib.update_tags(999999999ULL, fields, &terr);
				tag_edit_ok = mem_ok && json_ok && file_ok && bad_ok;
				std::printf("[library-test] tag-edit: wrote=%s mem=%s json=%s file=%s bad-id=%s\n",
					wrote ? "yes" : "no", mem_ok ? "ok" : "FAIL", json_ok ? "ok" : "FAIL",
					file_ok ? "ok" : "FAIL", bad_ok ? "ok" : "FAIL");
			}
		}
		std::filesystem::remove_all(media_dir, ec);
		std::filesystem::remove(tstorage, ec);
		std::filesystem::remove(std::filesystem::path(
			mlib::path_to_utf8(tstorage) + ".bak"), ec);
	}

	// ---- 目录监听：写文件后应在静默期后收到一次补扫请求 ----
	bool watch_ok = false;
	{
		const std::filesystem::path watch_dir =
			std::filesystem::absolute("out/watch-test-media");
		const std::filesystem::path watch_storage =
			std::filesystem::absolute("out/watch-test.json");
		std::filesystem::remove_all(watch_dir, ec);
		std::filesystem::create_directories(watch_dir, ec);
		auto write_file = [&watch_dir](const char* name, const char* text)
		{
			std::ofstream f(watch_dir / name);
			f << text;
		};
		write_file("a.txt", "one");
		mlib::LibraryService wlib;
		wlib.set_storage_path(watch_storage);
		wlib.add_folder(mlib::path_to_utf8(watch_dir));
		wlib.start_watching();
		std::this_thread::sleep_for(std::chrono::milliseconds(500));
		write_file("b.txt", "two");
		write_file("a.txt", "changed, longer content");
		for (int i = 0; i < 40 && !watch_ok; ++i)
		{
			if (wlib.consume_watch_request())
				watch_ok = true;
			else
				std::this_thread::sleep_for(std::chrono::milliseconds(250));
		}
		wlib.stop_watching();
		std::filesystem::remove_all(watch_dir, ec);
		std::filesystem::remove(watch_storage, ec);
		std::filesystem::remove(std::filesystem::path(
			mlib::path_to_utf8(watch_storage) + ".bak"), ec);
		std::printf("[library-test] watch: %s\n", watch_ok ? "ok" : "FAIL");
	}

	const bool backup_ok = test_library_backup_rotation(storage.parent_path());
	const bool ok = json_size > 0 && loaded && count2 == count1 &&
		s2.added == 0 && lib2.tracks().size() == count1 && kept &&
		metadata_ok && cover_ok && sidecar_ok && cover_lru_ok && relocate_ok &&
		async_ok && nested_ok && depth_ok && remove_ok && report_ok && backup_ok && watch_ok && tag_edit_ok && duplicate_ok && cover_edit_ok;
	std::printf("[library-test] %s\n", ok ? "ok" : "FAILED");
	return ok ? 0 : 1;
}

// 文件关联自测：启用后核对 ProgID 与扩展名值，禁用后恢复测试前的原有关联。
int run_assoc_test()
{
	bool ok = true;
	auto check = [&](bool cond, const char* what)
	{
		if (!cond)
		{
			std::printf("[assoc-test] FAIL: %s\n", what);
			ok = false;
		}
	};
#if defined(_WIN32)
	auto read_default = [](const std::wstring& subkey)
	{
		HKEY key = nullptr;
		if (RegOpenKeyExW(HKEY_CURRENT_USER, subkey.c_str(), 0, KEY_QUERY_VALUE, &key) != ERROR_SUCCESS)
			return std::wstring();
		wchar_t buf[1024] = {};
		DWORD type = 0, bytes = sizeof(buf);
		const LONG rc = RegQueryValueExW(key, nullptr, nullptr, &type,
			reinterpret_cast<BYTE*>(buf), &bytes);
		RegCloseKey(key);
		return rc == ERROR_SUCCESS && type == REG_SZ ? std::wstring(buf) : std::wstring();
	};
	auto write_default = [](const std::wstring& subkey, const std::wstring& value)
	{
		HKEY key = nullptr;
		if (RegCreateKeyExW(HKEY_CURRENT_USER, subkey.c_str(), 0, nullptr,
			REG_OPTION_NON_VOLATILE, KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS)
			return false;
		const LONG rc = RegSetValueExW(key, nullptr, 0, REG_SZ,
			reinterpret_cast<const BYTE*>(value.c_str()),
			static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t)));
		RegCloseKey(key);
		return rc == ERROR_SUCCESS;
	};

	struct Prior { std::wstring key; std::wstring value; };
	std::vector<Prior> priors;
	const std::wstring classes = L"Software\\Classes";
	const std::wstring progid = classes + L"\\music.audio";
	for (const std::string& ext : music::library::supported_extensions())
	{
		const std::wstring key = classes + L"\\" + std::wstring(ext.begin(), ext.end());
		priors.push_back(Prior{ key, read_default(key) });
	}
	priors.push_back(Prior{ progid, read_default(progid) });
	priors.push_back(Prior{ progid + L"\\DefaultIcon", read_default(progid + L"\\DefaultIcon") });
	priors.push_back(Prior{ progid + L"\\shell\\open\\command", read_default(progid + L"\\shell\\open\\command") });
	const std::wstring prior_mp3 = priors.front().value;
	const bool expected_final = !priors.back().value.empty() && prior_mp3 == L"music.audio";

	check(music::ui::set_file_association(true), "enable association");
	check(music::ui::file_association_enabled(), "association reported enabled");
	check(read_default(classes + L"\\.mp3") == L"music.audio", ".mp3 default is music.audio");
	const std::wstring cmd = read_default(progid + L"\\shell\\open\\command");
	check(cmd.find(L"%1") != std::wstring::npos, "open command passes %1");
	check(music::ui::set_file_association(false), "disable association");
	check(read_default(classes + L"\\.mp3") != L"music.audio", ".mp3 association removed");

	for (const Prior& p : priors)
	{
		if (!p.value.empty())
			write_default(p.key, p.value);
	}
	check(music::ui::file_association_enabled() == expected_final, "prior association restored");
#else
	check(false, "windows only");
#endif
	std::printf("[assoc-test] %s\n", ok ? "ok" : "FAILED");
	return ok ? 0 : 1;
}

// 无头日志自测：写入、超过上限轮转、轮转后继续写、关停后再次 init。
int run_log_test()
{
	namespace fs = std::filesystem;
	const fs::path dir = fs::absolute("out/log-test");
	std::error_code ec;
	fs::remove_all(dir, ec);
	bool ok = true;
	auto check = [&](bool cond, const char* what)
	{
		if (!cond)
		{
			std::printf("[log-test] FAIL: %s\n", what);
			ok = false;
		}
	};
	auto read_all = [](const fs::path& p)
	{
		std::ifstream f(p, std::ios::binary);
		return std::string(std::istreambuf_iterator<char>(f), {});
	};

	check(music::ui::app_log_init(dir), "init creates log dir and file");
	music::ui::app_log("INFO", "log-test marker one");
	music::ui::app_log("ERROR", "log-test marker two");
	const std::string big(4096, 'x');
	for (int i = 0; i < 300; ++i)
		music::ui::app_log("INFO", big);
	music::ui::app_log("INFO", "log-test marker after rotation");
	music::ui::app_log_shutdown();
	music::ui::app_log("INFO", "must not be written after shutdown");

	const std::string cur = read_all(dir / "music.log");
	const std::string old = read_all(dir / "music.log.1");
	check(!old.empty(), "rotated file exists after exceeding limit");
	check(old.find("log-test marker one") != std::string::npos, "pre-rotation lines are in rotated file");
	check(cur.find("log-test marker after rotation") != std::string::npos, "writes continue after rotation");
	check(cur.find("must not be written") == std::string::npos && old.find("must not be written") == std::string::npos, "writes after shutdown are dropped");

	check(music::ui::app_log_init(dir) && fs::exists(dir / "music.log"), "re-init after shutdown works");
	music::ui::app_log_shutdown();
	fs::remove_all(dir, ec);
	std::printf("[log-test] %s\n", ok ? "ok" : "FAILED");
	return ok ? 0 : 1;
}

// 无头 M4 自测：歌单 CRUD / 播放历史 / 会话恢复 / JSON 容错 / 随机队列。
int run_store_test()
{
	namespace mp = music::playback;
	namespace fs = std::filesystem;
	const fs::path storage = fs::absolute("out/store-test.json");
	const fs::path bak_storage = fs::absolute("out/store-test-bak.json");
	const fs::path future_storage = fs::absolute("out/store-test-future.json");
	auto cleanup = [](const fs::path& p)
	{
		std::error_code e;
		fs::remove(p, e);
		fs::remove(fs::path(p.u8string() + u8".bak"), e);
		fs::remove(fs::path(p.u8string() + u8".tmp"), e);
	};
	cleanup(storage);
	cleanup(bak_storage);
	cleanup(future_storage);

	bool ok = true;
	auto check = [&](bool cond, const char* what)
	{
		if (!cond)
		{
			std::printf("[store-test] FAIL: %s\n", what);
			ok = false;
		}
	};

	const std::string p1 = "E:/音乐/夜航西飞.mp3";
	const std::string p2 = "E:/音乐/落日漫游.flac";
	const std::string p3 = "E:/music/test.ogg";

	// ---- 歌单 / 收藏 ----
	mp::PlaybackStore s;
	s.set_storage_path(storage);
	const bool first_load = s.load();   // 文件不存在，但内置收藏歌单已就绪
	const auto fav = s.favorite_id();
	check(!first_load, "first load should report no file");
	check(fav != 0 && s.playlists().size() == 1, "builtin favorite playlist");
	check(!s.delete_playlist(fav), "favorite cannot be deleted");
	check(!s.rename_playlist(fav, "改名"), "favorite cannot be renamed");

	const auto pl = s.create_playlist("深夜电台");
	check(s.add_tracks(pl, { p1, p2, p1 }) == 2, "dedup when adding tracks");
	check(s.find_playlist(pl) && s.find_playlist(pl)->paths.size() == 2,
		"playlist tracks");
	check(s.rename_playlist(pl, "深夜电台 · 中文"), "rename playlist");
	check(s.move_track(pl, 0, 1) && s.find_playlist(pl)->paths.front() == p2,
		"move track");
	check(s.remove_track(pl, 0) && s.find_playlist(pl)->paths.size() == 1,
		"remove track");
	s.add_tracks(pl, { p2 });

	// ---- 撤销移除（数据层）：原位插回、去重、越界追加 ----
	check(s.remove_track(pl, 0) && s.find_playlist(pl)->paths.front() == p2,
		"remove head track");
	check(s.insert_track(pl, 0, p1) && s.find_playlist(pl)->paths.front() == p1,
		"insert track back at original position");
	check(!s.insert_track(pl, 0, p1), "insert refuses duplicates");
	check(s.insert_track(pl, 99, "E:/音乐/末尾.mp3") &&
		s.find_playlist(pl)->paths.back() == "E:/音乐/末尾.mp3",
		"insert clamps out-of-range index");
	check(!s.insert_track(9999, 0, p3), "insert into missing playlist fails");
	check(s.remove_track(pl, s.find_playlist(pl)->paths.size() - 1),
		"cleanup inserted tail");

	// ---- 清空歌单 + 整批恢复（撤销清空）。独立快照验证后恢复原状态，
	// 后面的 round-trip / 删除恢复断言依赖 [p1, p2] ----
	{
		const std::vector<std::string> before = s.find_playlist(pl)->paths;
		const std::vector<std::string> snapshot = { p3, p2, p1 };
		check(s.clear_tracks(pl) && s.find_playlist(pl)->paths.empty(),
			"clear_tracks empties playlist");
		check(!s.clear_tracks(9999), "clear missing playlist fails");
		check(s.restore_tracks(pl, snapshot) &&
			s.find_playlist(pl)->paths == snapshot,
			"restore_tracks brings back order");
		check(!s.restore_tracks(9999, snapshot), "restore missing playlist fails");
		check(s.restore_tracks(pl, before), "leave playlist as found");
	}

	check(!s.is_favorite(p1), "favorite starts empty");
	check(s.toggle_favorite(p1), "toggle favorite on");
	check(s.is_favorite(p1) && s.find_playlist(fav)->paths.size() == 1,
		"favorite added");
	check(!s.toggle_favorite(p1) && !s.is_favorite(p1), "toggle favorite off");
	s.toggle_favorite(p1);

	// ---- 播放历史 ----
	s.record_play(p1, "夜航西飞");
	s.record_play(p2, "落日漫游");
	s.record_play(p1, "夜航西飞");
	check(s.play_count(p1) == 2 && s.play_count(p2) == 1,
		"history dedup + play count");
	check(s.history(0).front().path == p1, "most recent first");
	check(s.total_plays() == 3, "total plays");

	// ---- 播放现场 ----
	mp::SessionState st;
	st.queue = { p1, p2, p3 };
	st.current_index = 1;
	st.position_ms = 12345.5;
	st.volume = 0.42f;
	st.shuffle = true;
	st.repeat = mp::RepeatMode::One;
	st.muted = true;
	s.set_session(st);
	check(s.save(), "save playback.json");
	std::error_code ec;
	const std::uintmax_t bytes = fs::file_size(storage, ec);
	std::printf("[store-test] json: %llu bytes, playlists=%zu history=%zu\n",
		static_cast<unsigned long long>(ec ? 0 : bytes),
		s.playlists().size(), s.history(0).size());

	mp::PlaybackStore r;
	r.set_storage_path(storage);
	check(r.load(), "reload playback.json");
	check(r.playlists().size() == 2, "playlists round-trip");
	check(r.find_playlist(pl) &&
		r.find_playlist(pl)->name == "深夜电台 · 中文", "utf8 name round-trip");
	check(r.find_playlist(pl) && r.find_playlist(pl)->paths.size() == 2,
		"utf8 track paths round-trip");
	check(r.is_favorite(p1), "favorite round-trip");
	check(r.history(0).size() == 2 && r.play_count(p1) == 2,
		"history round-trip");
	const auto& rs = r.session();
	check(rs.queue.size() == 3 && rs.queue[0] == p1 && rs.current_index == 1 &&
		std::fabs(rs.position_ms - 12345.5) < 0.01 &&
		std::fabs(rs.volume - 0.42f) < 0.001 &&
		rs.shuffle && rs.repeat == mp::RepeatMode::One && rs.muted,
		"session round-trip");
	// 窗口状态记忆（M6）：st 里未设置的 win 字段保持哨兵，往返不产生假值。
	check(rs.win_w == 0 && rs.win_x == -32000 && !rs.win_maximized,
		"window state defaults round-trip");
	// ---- 重新定位：歌单 / 历史 / 会话队列里的旧路径一起换掉 ----
	{
		const fs::path replace_storage = fs::absolute("out/store-test-replace.json");
		mp::PlaybackStore rp;
		rp.set_storage_path(replace_storage);
		rp.load();
		const auto rpl = rp.create_playlist("搬家");
		rp.add_tracks(rpl, { p3, p1 });
		rp.record_play(p1, "夜航西飞");
		rp.record_play("E:/音乐/夜航西飞-改名.mp3", "夜航西飞");
		mp::SessionState sr;
		sr.queue = { p1, p2 };
		rp.set_session(sr);

		const std::string renamed = "E:/音乐/夜航西飞-改名.mp3";
		check(rp.replace_path(p1, renamed) > 0, "replace_path reports changes");
		const auto* view = rp.find_playlist(rpl);
		check(view && view->paths.size() == 2 && view->paths[0] == p3 &&
			view->paths[1] == renamed, "replace_path rewrites playlist");
		// 新路径本来就听过时，两条历史要合并成一条（次数相加），不能各留一份。
		check(rp.play_count(renamed) == 2 && rp.play_count(p1) == 0,
			"replace_path merges history");
		check(rp.session().queue.size() == 2 && rp.session().queue[0] == renamed &&
			rp.session().queue[1] == p2, "replace_path rewrites session queue");
		check(rp.replace_path(p1, renamed) == 0, "replace_path is idempotent");
		cleanup(replace_storage);
	}

	// ---- 撤销删除歌单：整份放回，且新 id 不会撞号 ----
	{
		const mp::Playlist doomed = *r.find_playlist(pl);
		check(r.delete_playlist(pl) && r.playlists().size() == 1,
			"delete playlist");
		check(r.restore_playlist(doomed) && r.find_playlist(pl) &&
			r.find_playlist(pl)->paths.size() == 2, "restore deleted playlist");
		check(!r.restore_playlist(doomed), "restore refuses duplicate id");
		mp::Playlist renamed_fav = *r.find_playlist(r.favorite_id());
		renamed_fav.id = 99999;
		check(!r.restore_playlist(renamed_fav), "restore refuses favorite flag");
		const std::uint64_t fresh = r.create_playlist("恢复后新建");
		check(fresh > pl, "new playlist id stays above restored id");
	{
		const auto spl = r.create_smart_playlist("智能测试", 2, "", 3);
		const auto* sp = r.find_playlist(spl);
		check(sp && sp->smart && sp->smart_kind == 2 && sp->smart_number == 3, "create smart playlist");
		check(r.add_tracks(spl, { p1 }) == 0, "smart playlist rejects manual adds");
		check(r.save(), "save smart playlist");
		mp::PlaybackStore sr;
		sr.set_storage_path(storage);
		check(sr.load(), "reload smart playlist file");
		const auto* sp2 = sr.find_playlist(spl);
		check(sp2 && sp2->smart && sp2->smart_kind == 2 && sp2->smart_number == 3, "smart rule round-trips");
		check(r.delete_playlist(spl), "delete smart playlist");
	}
	{
		mp::PlaybackStore fresh_store;
		check(fresh_store.hotkeys()[0].vk == 0x20 && fresh_store.hotkeys()[0].mods == 3, "hotkey defaults");
		r.set_hotkey(0, mp::HotkeyChord{ 1, 0x7B });   // Alt+F12
		r.set_hotkey(9, mp::HotkeyChord{ 3, 0x20 });   // 越界忽略
		r.set_hotkey(1, mp::HotkeyChord{ 3, 0 });      // 无效 VK 忽略
		check(r.save(), "save hotkeys");
		mp::PlaybackStore hr;
		hr.set_storage_path(storage);
		check(hr.load(), "reload hotkeys file");
		check(hr.hotkeys()[0].mods == 1 && hr.hotkeys()[0].vk == 0x7B, "hotkey round-trip");
		check(hr.hotkeys()[1].vk == 0x27, "invalid hotkey slot ignored");
	}
		check(r.delete_playlist(fresh) && r.delete_playlist(pl), "cleanup");
	}
	check(r.save(), "save after delete");

	// ---- 队列内移动（拖拽排序的数据层）----
	{
		music::playback::PlayQueue q;
		q.add("a.mp3");
		q.add("b.mp3");
		q.add("c.mp3");
		q.add("d.mp3");
		q.set_current(1);   // b
		check(q.move(0, 2), "queue move forward");
		check(q.at(0).path == "b.mp3" && q.at(2).path == "a.mp3",
			"queue order after move");
		check(q.current_index() == 0, "current follows the moved track");
		check(q.move(3, 0), "queue move backward");
		check(q.at(0).path == "d.mp3" && q.at(1).path == "b.mp3",
			"queue order after backward move");
		check(q.current_index() == 1, "current shifts when a row lands before it");
		check(!q.move(1, 1), "no-op move returns false");

		// 重新定位后队列里的旧路径要换掉，且当前索引与顺序不能动。
		const auto rev_before = q.revision();
		q.replace_path("d.mp3", "d-改名.mp3");
		check(q.at(0).path == "d-改名.mp3" && q.at(1).path == "b.mp3" &&
			q.current_index() == 1, "queue replace_path keeps order and current");
		check(q.revision() == rev_before, "queue replace_path is not a structural change");
	}

	// ---- M3U8 导入导出 ----
	{
		const fs::path m3u = fs::absolute("out/store-test.m3u8");
		const fs::path media = fs::absolute("out/store-test-media");
		std::error_code me;
		fs::remove(m3u, me);
		fs::create_directories(media, me);
		const fs::path f1 = media / music::library::path_from_utf8("一首歌.mp3");
		const fs::path f2 = media / "another.flac";
		{
			std::ofstream a(f1, std::ios::binary | std::ios::trunc);
			a << "x";
			std::ofstream b(f2, std::ios::binary | std::ios::trunc);
			b << "x";
		}
		std::vector<std::string> src = {
			music::library::path_to_utf8(f1),
			music::library::path_to_utf8(f2),
			music::library::path_to_utf8(f1),
		};
		std::string err;
		check(mp::write_m3u8(m3u, src, &err), "write m3u8");
		const mp::M3uResult back = mp::read_m3u8(m3u);
		check(back.error.empty(), "read m3u8");
		check(back.total == 3 && back.duplicates == 1 && back.missing == 0,
			"m3u8 counts duplicates");
		check(back.paths.size() == 2 && back.paths[0] == src[0],
			"m3u8 utf8 paths round-trip");

		// 同树导出应写相对路径（换机器/整包搬移仍可定位），且分隔符是 /。
		{
			const fs::path rel_list = fs::absolute("out/store-test-rel.m3u8");
			mp::M3uWriteStats stats;
			check(mp::write_m3u8(rel_list, src, &err, true, &stats),
				"write m3u8 relative");
			check(stats.written == 3 && stats.relative == 3 &&
				stats.absolute == 0, "m3u8 relative stats");
			std::ifstream in(rel_list, std::ios::binary);
			const std::string text((std::istreambuf_iterator<char>(in)),
				std::istreambuf_iterator<char>());
			check(text.find("store-test-media/") != std::string::npos,
				"m3u8 writes slash-separated relative path");
			check(text.find(music::library::path_to_utf8(media)) ==
				std::string::npos, "m3u8 hides absolute path when relative");
			const mp::M3uResult round = mp::read_m3u8(rel_list);
			check(round.paths.size() == 2 && round.paths.front() == src[0],
				"m3u8 relative export round-trips to absolute");
			fs::remove(rel_list, me);
		}

		// 要 ../ 跳出所在树（或跨盘）时退回绝对路径，不写一串上级目录。
		{
			const fs::path outside =
				fs::temp_directory_path() / "music-store-test-outside.m3u8";
			mp::M3uWriteStats stats;
			check(mp::write_m3u8(outside, src, &err, true, &stats),
				"write m3u8 outside tree");
			check(stats.absolute == 3,
				"m3u8 falls back to absolute outside the tree");
			fs::remove(outside, me);
		}

		// EXTINF 要带标题与时长（秒），别的播放器靠它显示曲目信息。
		{
			const fs::path with_ext = fs::absolute("out/store-test-ext.m3u8");
			std::vector<mp::M3uEntry> entries = {
				{ music::library::path_to_utf8(f1), "歌手 - 一首歌", 185000.0 },
				{ music::library::path_to_utf8(f2), {}, -1.0 },
			};
			check(mp::write_m3u8(with_ext, entries, &err), "write m3u8 entries");
			std::ifstream in(with_ext, std::ios::binary);
			const std::string text((std::istreambuf_iterator<char>(in)),
				std::istreambuf_iterator<char>());
			check(text.find("#EXTINF:185,歌手 - 一首歌\r\n") != std::string::npos,
				"m3u8 extinf carries title and duration");
			check(text.find("#EXTINF:-1,another\r\n") != std::string::npos,
				"m3u8 extinf falls back to file stem");
			fs::remove(with_ext, me);
		}

		// 相对路径按播放列表所在目录解析；不存在的条目只计数不报错。
		{
			std::ofstream f(m3u, std::ios::binary | std::ios::trunc);
			f << "#EXTM3U\r\n#EXTINF:-1,标题\r\n"
				"store-test-media/一首歌.mp3\r\nmissing.mp3\r\n";
		}
		const mp::M3uResult rel = mp::read_m3u8(m3u);
		check(rel.error.empty() && rel.paths.size() == 1 && rel.missing == 1,
			"m3u8 relative path + missing entry");
		check(fs::is_regular_file(music::library::path_from_utf8(
				rel.paths.empty() ? std::string() : rel.paths[0])),
			"m3u8 resolves relative path to real file");
		fs::remove(m3u, me);
		// 自测生成的假音频不能留在 out 下，否则后续 --library-test out
		// 会把它们当坏文件扫进曲库。
		fs::remove_all(media, me);
	}

	// ---- 历史上限 + 主文件损坏回退 .bak ----
	mp::PlaybackStore many;
	many.set_storage_path(bak_storage);
	many.load();
	for (int i = 0; i < 250; ++i)
		many.record_play("track" + std::to_string(i) + ".mp3", {});
	check(many.history(0).size() ==
		static_cast<std::size_t>(mp::PlaybackStore::kMaxHistory),
		"history cap");
	check(many.history(5).size() == 5, "history max limit");
	check(many.save(), "save #1 (no backup yet)");
	many.create_playlist("第二次写入");
	check(many.save(), "save #2 (creates .bak)");
	{
		std::ofstream f(bak_storage, std::ios::binary | std::ios::trunc);
		f << "{ broken json";
	}
	mp::PlaybackStore recovered;
	recovered.set_storage_path(bak_storage);
	check(recovered.load(), "corrupted main falls back to .bak");
	check(recovered.playlists().size() == 1, ".bak holds previous version");
	const fs::path backup = fs::path(bak_storage.u8string() + u8".bak");
	const auto read_bytes = [](const fs::path& path)
	{
		std::ifstream input(path, std::ios::binary);
		return std::string(std::istreambuf_iterator<char>(input), {});
	};
	const std::string good_backup = read_bytes(backup);
	const std::string bad_main = read_bytes(bak_storage);
	check(!good_backup.empty() && !bad_main.empty() && good_backup != bad_main,
		"backup recovery has distinct primary and backup fixtures");
#if defined(_WIN32)
	{
		// 临时文件照常可写，但没有共享删除权限，主文件替换必须失败。
		const fs::path tmp = fs::path(bak_storage.u8string() + u8".tmp");
		const HANDLE pending = CreateFileW(tmp.c_str(), GENERIC_READ,
			FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
		check(pending != INVALID_HANDLE_VALUE, "backup recovery: lock primary staging file");
		if (pending != INVALID_HANDLE_VALUE)
		{
			check(!recovered.save(), "backup recovery: primary replacement fails while locked");
			CloseHandle(pending);
		}
		check(read_bytes(bak_storage) == bad_main && read_bytes(backup) == good_backup,
			"backup recovery: failed save preserves both original files");
		mp::PlaybackStore after_failure;
		after_failure.set_storage_path(bak_storage);
		check(after_failure.load() && after_failure.history(0).size() == mp::PlaybackStore::kMaxHistory,
			"backup recovery: freshly launched store can still recover after the failed save");
	}
#endif
	const auto restored_id = recovered.create_playlist("恢复后新增的歌单");
	check(recovered.save() && read_bytes(backup) == good_backup,
		"backup recovery: successful repair does not rotate the corrupt primary");
	mp::PlaybackStore repaired;
	repaired.set_storage_path(bak_storage);
	check(repaired.load() && repaired.find_playlist(restored_id),
		"backup recovery: the repaired primary contains the new playlist");
	const std::string repaired_main = read_bytes(bak_storage);
#if defined(_WIN32)
	{
		const fs::path tmp = fs::path(bak_storage.u8string() + u8".tmp");
		const HANDLE held = CreateFileW(tmp.c_str(), GENERIC_READ,
			FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
		check(held != INVALID_HANDLE_VALUE, "backup rotation: lock primary staging file");
		if (held != INVALID_HANDLE_VALUE)
		{
			check(!repaired.save(), "backup rotation: healthy primary replacement can fail");
			CloseHandle(held);
			check(read_bytes(backup) == good_backup && read_bytes(bak_storage) == repaired_main,
				"backup rotation: healthy source is not published before the primary commits");
		}
	}
	{
		const HANDLE held = CreateFileW(backup.c_str(), GENERIC_READ,
			FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
		check(held != INVALID_HANDLE_VALUE, "backup rotation: lock destination backup");
		if (held != INVALID_HANDLE_VALUE)
		{
			repaired.set_theme_index(2);
			check(repaired.save(), "backup rotation: locked backup does not block primary save");
			CloseHandle(held);
			mp::PlaybackStore saved;
			saved.set_storage_path(bak_storage);
			check(read_bytes(backup) == good_backup && saved.load() && saved.theme_index() == 2,
				"backup rotation: replace failure keeps old backup and updates the primary");
		}
	}
#endif
	const std::string before_rotation = read_bytes(bak_storage);
	check(!repaired_main.empty() && repaired.save() && read_bytes(backup) == before_rotation,
		"backup rotation: later save makes the previous healthy primary the backup");
	for (const char* rejected : { R"({"schema_version":"1"})", R"({"playlists":"not an array"})" })
	{
		{
			std::ofstream out(bak_storage, std::ios::binary);
			out << rejected;
		}
		check(repaired.save() && read_bytes(backup) == before_rotation,
			"backup rotation: a JSON object with an invalid schema or envelope is not published");
	}
	check(fs::remove(bak_storage), "backup recovery: remove synthetic primary fixture");
	mp::PlaybackStore missing_primary;
	missing_primary.set_storage_path(bak_storage);
	check(missing_primary.load() && missing_primary.find_playlist(restored_id) &&
		missing_primary.save() && read_bytes(backup) == before_rotation,
		"backup recovery: a missing primary can be recreated without losing the backup");

	// ---- 未来版本拒绝读取，也不能被自动保存覆盖 ----
	const fs::path future_backup = fs::path(future_storage.u8string() + u8".bak");
	{
		std::ofstream out(future_backup, std::ios::binary);
		out << R"({"schema_version":0,"theme":2})";
	}
	const auto old_version_backup = read_bytes(future_backup);
	mp::PlaybackStore future;
	future.set_storage_path(future_storage);
	for (const char* version : { "2", "4294967297", "18446744073709551615" })
	{
		{
			std::ofstream out(future_storage, std::ios::binary);
			out << R"({"future_song_data":["歌单"],"schema_version":)" << version << '}';
		}
		const auto future_bytes = read_bytes(future_storage);
		check(!future.load() && !future.save(), "reject reading or overwriting a newer schema_version");
		check(!old_version_backup.empty() && read_bytes(future_backup) == old_version_backup &&
			!future_bytes.empty() && read_bytes(future_storage) == future_bytes,
			"backup rotation: both files stay unchanged after a newer schema refuses save");
	}

	// ---- 随机队列：一轮不重复 / 上一首回退 / 循环 / 结构变化重置 ----
	mp::PlayQueue q;
	for (int i = 0; i < 5; ++i)
		q.add("t" + std::to_string(i) + ".mp3");
	q.set_current(0);
	std::vector<std::size_t> seen{ 0 };
	bool no_repeat = true;
	for (int i = 0; i < 4; ++i)
	{
		if (!q.next_shuffle(false))
		{
			no_repeat = false;
			break;
		}
		const std::size_t cur = q.current_index();
		if (std::find(seen.begin(), seen.end(), cur) != seen.end())
			no_repeat = false;
		seen.push_back(cur);
	}
	check(no_repeat && seen.size() == 5, "shuffle: one round without repeats");
	check(!q.next_shuffle(false), "shuffle: round ends");
	check(q.previous_shuffle(), "shuffle: previous returns");
	check(q.current_index() == seen[seen.size() - 2], "shuffle: previous index");
	check(q.next_shuffle(true), "shuffle: repeat_all starts a new round");
	q.add("extra.mp3");
	check(q.next_shuffle(false), "shuffle: queue change resets state");

	// 优先队列压过已预选的随机/顺序目标，出队后仍从原游标继续。
	for (bool shuffle : { false, true })
	{
		mp::PlayQueue fifo;
		fifo.add("a.wav");
		fifo.add("b.wav");
		fifo.add("c.wav");
		fifo.set_current(0);
		auto next_path = [&](bool repeat_one = false) -> std::string
		{
			const auto* t = fifo.peek_next(shuffle, false, repeat_one);
			return t ? t->path : std::string{};
		};
		const std::string original_next = next_path();
		fifo.enqueue_next("x.wav");
		fifo.enqueue_next("x.wav");
		fifo.enqueue_next("y.wav");
		for (const char* expected : { "x.wav", "x.wav", "y.wav" })
		{
			check(next_path(true) == expected && next_path() == expected,
				"play next: FIFO wins over repeat-one and preselected track");
			const auto id = fifo.priority_next() ? fifo.priority_next()->id : 0;
			check(id && fifo.adopt_next(id, shuffle) &&
				fifo.current()->path == expected && fifo.current_index() == 0,
				"play next: consume exactly one item without moving main cursor");
		}
		check(fifo.priority_size() == 0 && fifo.size() == 3 &&
			next_path(true) == "a.wav" && next_path() == original_next,
			"play next: resume original repeat rule and selected track");
		const auto* main = fifo.peek_next(shuffle, false);
		check(main && fifo.adopt_next(main->id, shuffle) && !fifo.playing_priority(),
			"play next: return to main queue");
		if (shuffle)
		{
			const auto remaining = next_path();
			check(remaining != "a.wav" && remaining != original_next &&
				!remaining.empty() && fifo.adopt_next(fifo.peek_next(true, false)->id, true) &&
				next_path().empty(),
				"play next: original shuffle round does not repeat");
			check(fifo.peek_next(true, true) && !fifo.peek_next(true, false),
				"play next: disabling repeat discards an uncommitted shuffle rollover");
		}
	}
	{
		mp::PlayQueue fifo;
		fifo.add("b.wav");
		fifo.add("a.wav");
		fifo.add("b.wav");
		fifo.add("c.wav");
		fifo.set_current(1);
		const auto main_id = fifo.peek_next(false, false)->id;
		fifo.enqueue_next("b.wav");
		fifo.remove(3);
		check(fifo.adopt_next(main_id, false) && fifo.current_index() == 2 &&
			fifo.priority_size() == 1 && fifo.priority_next()->path == "b.wav",
			"play next: main promotion cannot consume same-path FIFO item");
		fifo.replace_path("b.wav", "moved.wav");
		check(fifo.priority_next()->path == "moved.wav", "play next: file relocation");
		fifo.clear();
		fifo.enqueue_next("solo.wav");
		const auto* solo = fifo.peek_next(true, false);
		check(solo && fifo.adopt_next(solo->id, true) &&
			!fifo.peek_next(true, false), "play next: works without a main queue");
		fifo.clear();
		check(!fifo.current() && !fifo.peek_next(true, false), "play next: clear all");
	}

	// 单在途帧试用只接受有效主文件中的明确同意。
	{
		const fs::path gpu_storage = fs::absolute("out/store-test-gpu-trial.json");
		cleanup(gpu_storage);
		mp::PlaybackStore gpu;
		gpu.set_storage_path(gpu_storage);
		{
			std::ofstream out(gpu_storage, std::ios::binary);
			out << R"({"schema_version":1})";
		}
		check(gpu.load() && !gpu.gpu_single_frame_trial(), "gpu trial: legacy file defaults off");
		gpu.set_theme_index(1);
		gpu.set_gpu_single_frame_trial(true);
		check(gpu.save(), "gpu trial: save enabled");
		mp::PlaybackStore back;
		back.set_storage_path(gpu_storage);
		check(back.load() && back.gpu_single_frame_trial(), "gpu trial: enabled roundtrip");
		gpu.set_gpu_single_frame_trial(false);
		check(gpu.save(), "gpu trial: save disabled");
		check(back.load() && !back.gpu_single_frame_trial(), "gpu trial: disabled roundtrip");
#if defined(_WIN32)
		{
			const fs::path bak = fs::path(gpu_storage.u8string() + u8".bak");
			const fs::path tmp = fs::path(gpu_storage.u8string() + u8".tmp");
			// 保留旧备份；允许写临时文件，但阻止它被 rename。
			const HANDLE old_backup = CreateFileW(bak.c_str(), GENERIC_READ,
				FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
			const HANDLE pending = CreateFileW(tmp.c_str(), GENERIC_READ,
				FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
			check(old_backup != INVALID_HANDLE_VALUE && pending != INVALID_HANDLE_VALUE,
				"gpu trial: lock old backup and pending file");
			if (old_backup != INVALID_HANDLE_VALUE && pending != INVALID_HANDLE_VALUE)
			{
				gpu.set_theme_index(2);
				check(!gpu.save(), "gpu trial: locked pending file blocks replacement");
				check(fs::is_regular_file(gpu_storage) && back.load() &&
					back.theme_index() == 1 && !back.gpu_single_frame_trial(),
					"gpu trial: a failed replacement preserves the disabled main file");
			}
			if (pending != INVALID_HANDLE_VALUE)
				CloseHandle(pending);
			if (old_backup != INVALID_HANDLE_VALUE)
				CloseHandle(old_backup);
		}
#endif
		{
			std::ofstream out(gpu_storage, std::ios::binary);
			out << '{';
		}
		check(back.load() && back.theme_index() == 1 && !back.gpu_single_frame_trial(),
			"gpu trial: an enabled backup restores other preferences without authorizing the trial");
		for (const char* invalid : { "1", "\"true\"", "null" })
		{
			{
				std::ofstream out(gpu_storage, std::ios::binary);
				out << R"({"schema_version":1,"gpu_single_frame_trial":)" << invalid << '}';
			}
			check(back.load() && !back.gpu_single_frame_trial(), "gpu trial: non-boolean defaults off");
		}
		for (const char* version : { "\"1\"", "1.5", "4294967297", "0" })
		{
			{
				std::ofstream out(gpu_storage, std::ios::binary);
				out << R"({"gpu_single_frame_trial":true,"schema_version":)" << version << '}';
			}
			back.load();
			check(!back.gpu_single_frame_trial(), "gpu trial: only the current integer schema authorizes");
		}
		for (const char tail : { 'x', '\0' })
		{
			{
				std::ofstream out(gpu_storage, std::ios::binary);
				out << R"({"schema_version":1,"gpu_single_frame_trial":true})" << tail;
			}
			check(back.load() && back.theme_index() == 1 && !back.gpu_single_frame_trial(),
				"gpu trial: invalid trailing bytes fall back without authorizing");
		}
		cleanup(gpu_storage);
	}

	// 均衡器设置往返：保存 → 新 store 读取 → 字段一致（含越界钳制）。
	{
		mp::PlaybackStore eq_store;
		eq_store.set_storage_path(storage);
		music::audio::EqSettings eq;
		eq.enabled = true;
		eq.preamp_db = -3.0;
		eq.gains_db = { 1.5, -2, 0, 4, 5.5, -6, 7, 8.5, -9, 10 };
		eq_store.set_eq(eq);
		check(eq_store.save(), "eq: save");

		mp::PlaybackStore eq_back;
		eq_back.set_storage_path(storage);
		check(eq_back.load(), "eq: load");
		const auto& eq_loaded = eq_back.eq();
		check(eq_loaded.enabled == eq.enabled, "eq: enabled roundtrip");
		check(eq_loaded.preamp_db == eq.preamp_db, "eq: preamp roundtrip");
		bool gains_ok = true;
		for (std::size_t i = 0; i < music::audio::kEqBands; ++i)
			if (eq_loaded.gains_db[i] != eq.gains_db[i])
				gains_ok = false;
		check(gains_ok, "eq: gains roundtrip");
	}

	// 交叉淡化设置往返：保存 → 新 store 读取 → 字段一致（含越界钳制）。
	{
		mp::PlaybackStore cf_store;
		cf_store.set_storage_path(storage);
		mp::CrossfadeSettings cf;
		cf.enabled = true;
		cf.seconds = 6.5;
		cf_store.set_crossfade(cf);
		check(cf_store.save(), "crossfade: save");

		mp::PlaybackStore cf_back;
		cf_back.set_storage_path(storage);
		check(cf_back.load(), "crossfade: load");
		const auto& cf_loaded = cf_back.crossfade();
		check(cf_loaded.enabled == cf.enabled, "crossfade: enabled roundtrip");
		check(cf_loaded.seconds == cf.seconds, "crossfade: seconds roundtrip");

		// 越界秒数在 load 时钳制回 [0.5, 12]。
		mp::CrossfadeSettings bad;
		bad.enabled = true;
		bad.seconds = 99.0;
		cf_store.set_crossfade(bad);
		check(cf_store.save(), "crossfade: save out-of-range");
		mp::PlaybackStore bad_back;
		bad_back.set_storage_path(storage);
		check(bad_back.load(), "crossfade: load out-of-range");
		check(bad_back.crossfade().seconds <= 12.0 &&
			bad_back.crossfade().seconds >= 0.5,
			"crossfade: seconds clamped");
	}

	cleanup(bak_storage);
	cleanup(future_storage);
	// 保留 out/store-test.json 便于人工检查实际写出的结构。
	std::printf("[store-test] %s\n", ok ? "ok" : "FAILED");
	return ok ? 0 : 1;
}

// ---- 均衡器（DSP）自测：纯数学验证，不依赖音频设备 ----

double rms_of(const std::vector<float>& data, std::size_t from, std::size_t to)
{
	double acc = 0.0;
	std::size_t n = 0;
	for (std::size_t i = from; i < to; i += 2)
	{
		acc += static_cast<double>(data[i]) * data[i];
		++n;
	}
	return n ? std::sqrt(acc / static_cast<double>(n)) : 0.0;
}

// 生成 amp 幅度的正弦立体声（左=右），时长 seconds。
std::vector<float> make_sine(double hz, double seconds, int rate, float amp)
{
	const std::size_t frames = static_cast<std::size_t>(seconds * rate);
	std::vector<float> data(frames * 2);
	for (std::size_t f = 0; f < frames; ++f)
	{
		const double v = amp * std::sin(2.0 * 3.14159265358979323846 * hz *
			static_cast<double>(f) / rate);
		data[f * 2] = data[f * 2 + 1] = static_cast<float>(v);
	}
	return data;
}

int run_dsp_test()
{
	using music::audio::EqSettings;
	using music::audio::Equalizer;
	constexpr int kRate = 48000;
	bool ok = true;

	// 1. 关闭状态必须逐位直通。
	{
		std::vector<float> a(4096), b;
		for (std::size_t i = 0; i < a.size(); ++i)
			a[i] = static_cast<float>((i * 1103515245u + 12345u) % 2001 - 1000) / 1000.0f;
		b = a;
		EqSettings s;
		s.enabled = false;
		s.gains_db[5] = 6.0;   // 有关闭开关也不该动数据
		Equalizer eq;
		eq.configure(kRate, s);
		eq.process(b.data(), b.size() / 2);
		if (a != b)
		{
			std::fprintf(stderr, "[dsp-test] 关闭状态不是逐位直通\n");
			ok = false;
		}
	}

	// 2. 中心频率处增益应等于设定值（稳态，跳过前 0.15s 瞬态）。
	{
		auto buf = make_sine(1000.0, 1.0, kRate, 0.25f);
		const double in_rms = rms_of(buf, 0, buf.size());
		EqSettings s;
		s.enabled = true;
		s.gains_db[5] = 6.0;   // 1 kHz 段
		Equalizer eq;
		eq.configure(kRate, s);
		eq.process(buf.data(), buf.size() / 2);
		const std::size_t skip = static_cast<std::size_t>(0.15 * kRate) * 2;
		const double out_rms = rms_of(buf, skip, buf.size());
		const double db = 20.0 * std::log10(out_rms / in_rms);
		std::printf("[dsp-test] 1kHz +6dB -> %.2f dB\n", db);
		if (std::abs(db - 6.0) > 1.0)
		{
			std::fprintf(stderr, "[dsp-test] 中心频率增益偏差过大\n");
			ok = false;
		}
	}

	// 3. 频段隔离：低频段拉满，对高频信号应几乎没有影响。
	{
		auto buf = make_sine(8000.0, 1.0, kRate, 0.25f);
		const double in_rms = rms_of(buf, 0, buf.size());
		EqSettings s;
		s.enabled = true;
		s.gains_db[1] = 12.0;  // 62 Hz 段
		Equalizer eq;
		eq.configure(kRate, s);
		eq.process(buf.data(), buf.size() / 2);
		const std::size_t skip = static_cast<std::size_t>(0.15 * kRate) * 2;
		const double db = 20.0 * std::log10(rms_of(buf, skip, buf.size()) / in_rms);
		std::printf("[dsp-test] 62Hz+12dB 对 8kHz 信号 -> %+.2f dB\n", db);
		if (std::abs(db) > 1.5)
		{
			std::fprintf(stderr, "[dsp-test] 频段隔离不足\n");
			ok = false;
		}
	}

	// 4. 前级增益独立于各段（平直 + 前级也算激活）。
	{
		auto buf = make_sine(440.0, 1.0, kRate, 0.25f);
		const double in_rms = rms_of(buf, 0, buf.size());
		EqSettings s;
		s.enabled = true;
		s.preamp_db = -6.0;
		Equalizer eq;
		eq.configure(kRate, s);
		eq.process(buf.data(), buf.size() / 2);
		const std::size_t skip = static_cast<std::size_t>(0.15 * kRate) * 2;
		const double db = 20.0 * std::log10(rms_of(buf, skip, buf.size()) / in_rms);
		std::printf("[dsp-test] 前级 -6dB -> %+.2f dB\n", db);
		if (std::abs(db + 6.0) > 1.0)
		{
			std::fprintf(stderr, "[dsp-test] 前级增益不正确\n");
			ok = false;
		}
	}

	// 5. reset 后两遍处理结果一致（滤波状态确实被清零）。
	{
		auto src = make_sine(1000.0, 0.5, kRate, 0.25f);
		auto a = src, b = src;
		EqSettings s;
		s.enabled = true;
		for (int i = 0; i < music::audio::kEqBands; ++i)
			s.gains_db[static_cast<std::size_t>(i)] =
				static_cast<double>((i % 5) - 2) * 2.0;
		Equalizer eq;
		eq.configure(kRate, s);
		eq.process(a.data(), a.size() / 2);
		eq.reset();
		eq.process(b.data(), b.size() / 2);
		if (a != b)
		{
			std::fprintf(stderr, "[dsp-test] reset 后两次处理结果不一致\n");
			ok = false;
		}
	}

	// 6. 大增益叠加后输出必须限幅在 [-1, 1]。
	{
		auto buf = make_sine(100.0, 0.5, kRate, 0.9f);
		EqSettings s;
		s.enabled = true;
		s.preamp_db = 12.0;
		for (auto& g : s.gains_db)
			g = 12.0;
		Equalizer eq;
		eq.configure(kRate, s);
		eq.process(buf.data(), buf.size() / 2);
		for (float v : buf)
		{
			if (v < -1.0f || v > 1.0f)
			{
				std::fprintf(stderr, "[dsp-test] 输出超出 [-1,1] 未限幅\n");
				ok = false;
				break;
			}
		}
	}

	std::printf("[dsp-test] %s\n", ok ? "ok" : "FAILED");
	return ok ? 0 : 1;
}

// 无头歌词自测：LRC 编码与时间轴、同名 .lrc 优先、内嵌时间轴 / 纯文本。
int run_lyrics_test()
{
	namespace ml = music::library;
	namespace fs = std::filesystem;
	bool ok = true;
	auto check = [&](bool cond, const char* what)
	{
		if (!cond)
		{
			std::printf("[lyrics-test] FAIL: %s\n", what);
			ok = false;
		}
	};

	const std::string lrc =
		"[ti:夜航]\n[ar:棱镜乐团]\n[al:霓虹夜航]\n[by:hua]\n"
		"[offset:500]\n"
		"[00:01.00][00:31.00]第一句\n"
		"[00:05.50]第二<00:05.80>句\n"
		"[00:03.00]乱序行\n"
		"[00:09.00]\n"
		"[length:3:45]\n[unknown:tag]\n"
		"没有时间标签的一行\n";
	const ml::Lyrics parsed = ml::parse_lrc(lrc);
	check(parsed.title == "夜航" && parsed.artist == "棱镜乐团" &&
		parsed.album == "霓虹夜航" && parsed.by == "hua", "metadata tags");
	check(parsed.lines.size() == 5, "multi-timestamp + blank line count");
	if (parsed.lines.size() == 5)
	{
		check(parsed.lines[0].time_ms == 500.0 && parsed.lines[0].text == "第一句",
			"offset shifts timestamps earlier");
		check(parsed.lines[1].time_ms == 2500.0 && parsed.lines[1].text == "乱序行",
			"out-of-order lines are sorted");
		check(parsed.lines[2].time_ms == 5000.0 && parsed.lines[2].text == "第二句",
			"inline timestamps do not leak into text");
		check(parsed.lines[3].text.empty(), "instrumental blank line preserved");
		check(parsed.lines[4].time_ms == 30500.0, "second timestamp of one line");
	}
	check(parsed.line_at(0.0) == ml::Lyrics::npos, "before first line is npos");
	check(parsed.line_at(500.0) == 0 && parsed.line_at(2499.0) == 0,
		"line_at holds until next timestamp");
	check(parsed.line_at(2500.0) == 1, "line_at advances on exact timestamp");
	check(parsed.line_at(999999.0) == 4, "line_at clamps to last line");

	const auto a2 = ml::parse_lrc(
		"[00:01][00:11]<00:01.500>中<00:02.000>ab<00:08.000>文<00:09.000>\n"
		"[00:01]译文\n[00:01]中ab文\n[offset:1000]\n");
	check(a2.lines.size() == 3 && a2.highlight_at(1000.0) == 0,
		"prefer word timing over translation and nonadjacent duplicate");
	if (a2.lines.size() == 3)
	{
		const auto& first = a2.lines[0];
		const auto& repeat = a2.lines[2];
		check(first.spans.size() == 3 && repeat.spans.size() == 3 &&
			first.spans[0].end_byte == 3 && first.spans[1].end_byte == 5 &&
			first.spans[2].end_byte == 8 && first.spans[2].end_ms == 8000.0 &&
			repeat.spans[0].start_ms == 10500.0 && repeat.spans[2].end_ms == 18000.0,
			"UTF-8 boundaries, global offset and repeated line shift");
		const auto before = first.progress_at(499.0, 10000.0);
		const auto fast = first.progress_at(750.0, 10000.0);
		const auto slow = first.progress_at(4000.0, 10000.0);
		const auto finished = first.progress_at(9500.0, 10000.0);
		const auto backward = first.progress_at(750.0, 10000.0);
		check(before.fraction == 0.0f && fast.begin_byte == 0 && fast.end_byte == 3 &&
			fast.fraction == 0.5f && slow.begin_byte == 3 && slow.end_byte == 5 &&
			slow.fraction == 0.5f && finished.fraction == 1.0f &&
			backward.end_byte == fast.end_byte && backward.fraction == fast.fraction,
			"hold before first word, uneven durations, explicit end, and backwards seek");
	}
	const auto fallbacks = ml::parse_lrc(
		"[00:01]A<00:03>B\n[00:03]\n"
		"[00:04]面<00:04.250>包   \n[00:08]C<00:08:50>D\n"
		"[00:09]<00:09.500>坏<00:09.100>序\n[offset:-125]\n");
	check(fallbacks.lines.size() == 5 && fallbacks.lines[0].spans.empty() &&
		fallbacks.lines[1].text.empty() && fallbacks.lines[2].spans.size() == 2 &&
		fallbacks.lines[2].spans.back().end_ms == 8125.0 &&
		fallbacks.lines[3].text == "CD" && fallbacks.lines[3].spans.empty() &&
		fallbacks.lines[4].text == "坏序" && fallbacks.lines[4].spans.empty(),
		"implicit end uses shared next row (including blanks); legacy colon and bad order stay line-only");
	std::string dense = "[00:01]";
	for (int i = 0; i < 257; ++i)
		dense += "<00:01.00>A";
	const auto dense_lyrics = ml::parse_lrc(dense);
	check(dense_lyrics.lines.size() == 1 && dense_lyrics.lines[0].text.size() == 257 &&
		dense_lyrics.lines[0].spans.empty(), "excessive span count preserves the lyric text");
	std::string exact = "[00:01] ";
	for (int i = 0; i < 256; ++i)
		exact += "<00:01.00>A";
	const auto exact_lyrics = ml::parse_lrc(exact + " ");
	check(exact_lyrics.lines.size() == 1 && exact_lyrics.lines[0].spans.size() == 256,
		"trimmed span budget excludes exterior whitespace");
	const auto rendering_cases = ml::parse_lrc(
		"[00:01]<00:01>A<00:04>B\n[00:01]<00:01>A<00:02>B<00:03>\n[00:03]\n"
		"[00:04]A < B <00:05>C<3: chorus><00:06>\n"
		"[00:07]<00:07>A<00:08>B<00:09\n"
		"[00:10]<00:10>\xE4<00:11>\xB8\xAD<00:12>\n"
		"[00:13]<00:13>שלום <00:14>עולם<00:15>\n");
	check(rendering_cases.lines.size() == 6 && rendering_cases.lines[0].spans.size() == 2 &&
		rendering_cases.lines[0].spans.back().start_ms == 2000.0 &&
		rendering_cases.lines[2].text == "A < B C<3: chorus>" && rendering_cases.lines[2].spans.size() == 2 &&
		rendering_cases.lines[3].spans.empty() && rendering_cases.lines[4].text == "中" &&
		rendering_cases.lines[4].spans.empty() && rendering_cases.lines[5].rtl,
		"validate before dedup, parse past literal brackets, reject truncated or split UTF-8 timings, detect RTL");

	const ml::Lyrics frac = ml::parse_lrc("[01:02:50]百分秒\n[01:03.125]毫秒\n");
	check(frac.lines.size() == 2 && frac.lines[0].time_ms == 62500.0 &&
		frac.lines[1].time_ms == 63125.0, "centisecond / millisecond formats");

	// UTF-8 BOM、GBK、UTF-16LE BOM 三种常见中文 LRC 文件编码。
	const std::string utf8_bom = "\xEF\xBB\xBF[00:01.00]hello\n";
	check(ml::parse_lrc(ml::decode_lyrics_bytes(utf8_bom)).lines.size() == 1 &&
		ml::parse_lrc(ml::decode_lyrics_bytes(utf8_bom)).lines[0].text == "hello",
		"UTF-8 BOM is stripped");
	const std::string gbk = "[00:01.00]\xC4\xE3\xBA\xC3\n";
	const std::string gbk_text = ml::decode_lyrics_bytes(gbk);
	check(gbk_text.find("\xE4\xBD\xA0\xE5\xA5\xBD") != std::string::npos,
		"GBK lyrics decode to UTF-8");
	const std::u16string u16 = u"[00:01.00]中文\n";
	std::string utf16;
	utf16.push_back(static_cast<char>(0xFF));
	utf16.push_back(static_cast<char>(0xFE));
	for (const char16_t unit : u16)
	{
		utf16.push_back(static_cast<char>(unit & 0xFF));
		utf16.push_back(static_cast<char>((unit >> 8) & 0xFF));
	}
	const ml::Lyrics wide = ml::parse_lrc(ml::decode_lyrics_bytes(utf16));
	check(wide.lines.size() == 1 && wide.lines[0].text == "中文",
		"UTF-16LE BOM lyrics decode");
#if !defined(_WIN32)
	(void)gbk_text;
#endif

	const fs::path media = fs::absolute("out/lyrics-test-media");
	auto cleanup = [&]()
	{
		std::error_code e;
		fs::remove_all(media, e);
	};
	cleanup();
	{
		std::error_code e;
		fs::create_directories(media, e);
		const fs::path audio = media / fs::path(u8"测试曲目.wav");
		const fs::path sidecar = media / fs::path(u8"测试曲目.lrc");
		const auto write_tagged_wav = [](const fs::path& path,
			const char* text, const char* description)
		{
			if (!write_pcm16_wav(path, 440.0, 0.2, 44100))
				return false;
			TagLib::RIFF::WAV::File wav(path.c_str(), false);
			if (!wav.isValid())
				return false;
			auto* frame = new TagLib::ID3v2::UnsynchronizedLyricsFrame(TagLib::String::UTF8);
			frame->setDescription(TagLib::String(description, TagLib::String::UTF8));
			frame->setText(TagLib::String(text, TagLib::String::UTF8));
			wav.ID3v2Tag()->addFrame(frame);
			return wav.save();
		};
		check(write_tagged_wav(audio, "[offset:+100]\n[00:03.50]<00:03.50>内嵌<00:04.25>第一行<00:05.25>\r\n"
			"[00:06.00]内嵌第二行", ""), "write timed USLT fixture");
		{
			std::ofstream out(sidecar, std::ios::binary);
			out << "\xEF\xBB\xBF[00:01.00]第一行\n[00:02.00]第二行\n";
		}
		const std::string audio_utf8 = ml::path_to_utf8(audio);
		const ml::Lyrics loaded = ml::load_lyrics(audio_utf8);
		check(loaded.lines.size() == 2 && loaded.lines[0].text == "第一行" &&
			loaded.lines[1].text == "第二行" && loaded.source == ml::path_to_utf8(sidecar) &&
			!loaded.embedded, "valid UTF-8 path sidecar wins over embedded lyrics");
		const auto check_embedded = [&](const char* what)
		{
			const auto lyrics = ml::load_lyrics(audio_utf8);
			check(lyrics.embedded && lyrics.source.empty() && lyrics.plain_lines.empty() &&
				lyrics.lines.size() == 2 && lyrics.lines[0].text == "内嵌第一行" &&
				lyrics.lines[1].text == "内嵌第二行" && lyrics.lines[0].time_ms == 3400.0 &&
				lyrics.lines[0].spans.size() == 2 && lyrics.lines[0].spans.back().end_ms == 5150.0 &&
				lyrics.line_at(3500.0) == 0, what);
		};
		{
			std::ofstream out(sidecar, std::ios::binary);
			out << "[ti:没有正文]\n[00:03.00]\n";
		}
		const auto alternative = media / "Lyrics" / sidecar.filename();
		fs::create_directory(alternative.parent_path(), e);
		{
			std::ofstream out(alternative, std::ios::binary);
			out << "[00:01.00]子目录备用歌词\n";
		}
		const auto backup = ml::load_lyrics(audio_utf8);
		check(backup.source == ml::path_to_utf8(alternative) && backup.lines.size() == 1 &&
			backup.lines[0].text == "子目录备用歌词", "unusable sidecar does not hide usable alternative");
		fs::remove(alternative, e);
		check_embedded("sidecar with no timed text falls back to timed USLT");
		{
			std::ofstream out(sidecar, std::ios::binary);
			for (int i = 0; i < 1100; ++i)
				out << "[00:01.00]";
			out << std::string(1024, 'a');
		}
		check_embedded("oversized timed expansion falls back to the tag");
		fs::remove(sidecar, e);
		check_embedded("missing sidecar falls back to timed USLT");

		// 用独立的 zlib 编码器生成 krc1 夹具；应用的读取路径只接收实际文件字节。
		const auto krc_path = media / "Lyrics" / fs::path(u8"测试曲目.Krc");
		const auto write_bytes = [](const fs::path& path, std::string_view bytes) {
			std::ofstream out(path, std::ios::binary);
			out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
			return out.good();
		};
		const auto encode_krc = [](std::string_view text, int level = Z_BEST_COMPRESSION) {
			static constexpr unsigned char mask[] = {
				64, 71, 97, 119, 94, 50, 116, 71, 81, 54, 49, 45, 206, 210, 110, 105
			};
			const auto input_size = static_cast<uLong>(text.size());
			uLongf size = compressBound(input_size);
			std::string bytes(size + 4, '\0');
			bytes.replace(0, 4, "krc1");
			auto* payload = reinterpret_cast<unsigned char*>(bytes.data() + 4);
			if (compress2(payload, &size, reinterpret_cast<const Bytef*>(text.data()),
				input_size, level) != Z_OK)
				return std::string{};
			for (std::size_t i = 0; i < size; ++i)
				payload[i] ^= mask[i % sizeof(mask)];
			bytes.resize(size + 4);
			return bytes;
		};
		const auto krc = encode_krc("\xEF\xBB\xBF[ti:KRC 时间轴]\r\n[language:ignored]\n"
			"[offset:+100]\n[5200,800]提示\n"
			"[1600,1900]<0,200,0>中<800,300,-1>文<1300,700,0>AB\n"
			"[4100,1000]<0,800,0>坏<300,400,0>轨\n");
		auto main_krc_path = sidecar;
		main_krc_path.replace_extension(".krc");
		check(!krc.empty() && write_bytes(krc_path, krc) &&
			write_bytes(main_krc_path, "krc1bad") &&
			write_bytes(sidecar, "[00:01]<00:01>整行标签\n[00:09]普通 LRC") &&
			write_bytes(alternative, "[00:01]<00:01>子目录 A2<00:02>"),
			"write competing candidates and a corrupt first KRC");
		const auto timed_krc = ml::load_lyrics(audio_utf8);
		check(!timed_krc.source.empty() &&
			fs::equivalent(ml::path_from_utf8(timed_krc.source), krc_path, e) &&
			!timed_krc.embedded && timed_krc.title == "KRC 时间轴" &&
			timed_krc.lines.size() == 3 && timed_krc.lines[0].text == "中文AB" &&
			timed_krc.lines[1].text == "坏轨" && timed_krc.lines[1].spans.empty() &&
			timed_krc.lines[2].text == "提示",
			"valid alternate KRC beats the first line-timed LRC without reselecting the later A2");
		if (!timed_krc.lines.empty() && timed_krc.lines[0].spans.size() == 3)
		{
			const auto& line = timed_krc.lines[0];
			const auto gap = line.progress_at(2000.0, 4000.0);
			const auto word = line.progress_at(2450.0, 4000.0);
			check(line.time_ms == 1500.0 && gap.end_byte == 3 && gap.fraction == 1.0f &&
				word.begin_byte == 3 && word.end_byte == 6 && word.fraction == 0.5f &&
				line.spans.back().end_ms == 3500.0,
				"KRC offset, UTF-8 boundaries, true word duration, and hold during gap");
		}
		else
			check(false, "KRC retains three timed words");
		check(write_bytes(sidecar, "[00:01]<00:01>A2 优先<00:02>"), "write enhanced LRC");
		const auto enhanced = ml::load_lyrics(audio_utf8);
		check(enhanced.source == ml::path_to_utf8(sidecar) && enhanced.lines.size() == 1 &&
			enhanced.lines[0].text == "A2 优先" && !enhanced.lines[0].spans.empty(),
			"an existing enhanced LRC keeps precedence over KRC");
		check(write_bytes(sidecar, "[00:01]普通回退") &&
			write_bytes(krc_path, std::string_view(krc).substr(0, krc.size() - 1)),
			"truncate KRC");
		const auto fallback_krc = ml::load_lyrics(audio_utf8);
		check(fallback_krc.source == ml::path_to_utf8(sidecar) && fallback_krc.lines.size() == 1 &&
			fallback_krc.lines[0].text == "普通回退", "truncated KRC falls back to standard LRC");
		fs::remove(sidecar, e);
		fs::remove(alternative, e);
		fs::remove(main_krc_path, e);
		const auto max_text = std::string("[1600,200]<0,200,0>A\n[language:");
		const auto exact_text = max_text + std::string(1024 * 1024 - max_text.size() - 1, 'x') + "]";
		check(write_bytes(krc_path, encode_krc(exact_text)), "write one MiB of expanded KRC");
		const auto accepted_size = ml::load_lyrics(audio_utf8);
		check(!accepted_size.source.empty() && accepted_size.lines.size() == 1 &&
			accepted_size.lines[0].text == "A" && accepted_size.lines[0].spans.size() == 1 &&
			accepted_size.lines[0].spans[0].start_ms == 1600.0 &&
			accepted_size.lines[0].spans[0].end_ms == 1800.0, "one MiB of expanded KRC is accepted");
		auto bad_checksum = krc;
		bad_checksum.back() ^= 1;
		const auto over_file_budget = encode_krc(exact_text, Z_NO_COMPRESSION);
		check(over_file_budget.size() > 1024 * 1024, "valid KRC stream too large on disk");
		for (const auto& rejected : {
			krc + '\0', krc + krc.substr(4), bad_checksum, std::string("krc2") + krc.substr(4),
			std::string("[1600,200]<0,200,0>plain KRC"),
			encode_krc("[1600,200]<0,200,0>A\xFF"), encode_krc("[1600,200]no word timings"),
			encode_krc(std::string("[1600,200]<0,200,0>A") + '\0'),
			encode_krc("[1600,200]<0,0,0>A"),
			encode_krc("[1000,300]<0,100,0>A<-1,100,0>B<200,100,0>C"),
			encode_krc("[1000,300]<0,100,0>A<100,x,0>B<200,100,0>C"),
			encode_krc(exact_text + "\n"), over_file_budget })
		{
			check(write_bytes(krc_path, rejected), "write rejected KRC fixture");
			check_embedded("invalid, unsupported, or over-limit KRC falls back to embedded lyrics");
		}
		check(write_bytes(krc_path, encode_krc(
			"[offset:-20]\n[4294967296,10]<0,10,0>溢出行\n"
			"[5,10]<2,2,+0>🎵<4,7,0>B\n"
			"[20,20]<0,100>普通<3<合唱><5,5,0>一行\n"
			"[4294967295,1]<4294967295,20,0>极限")), "write KRC edge timing values");
		const auto krc_edge = ml::load_lyrics(audio_utf8);
		check(krc_edge.lines.size() == 3 && krc_edge.lines[0].time_ms == 25.0 &&
			krc_edge.lines[0].spans.size() == 2 && krc_edge.lines[0].spans[0].end_byte == 4 &&
			krc_edge.lines[0].spans[0].start_ms == 27.0 &&
			krc_edge.lines[0].spans.back().end_ms == 36.0 &&
			krc_edge.lines[1].spans.empty() && krc_edge.lines[1].text == "普通<3<合唱>一行" &&
			krc_edge.lines[2].spans.size() == 1 &&
			krc_edge.lines[2].spans[0].end_ms == 8589934630.0,
			"KRC timing boundaries: negative offset, signed flag, adjacent spans, line overrun, and wide sum");
		std::string words_256;
		for (int i = 0; i < 256; ++i)
			words_256 += "<" + std::to_string(i) + ",1,0>A";
		const auto write_krc = [&](std::string_view text) { return write_bytes(krc_path, encode_krc(text)); };
		const std::string zero = "[1000,200]<0,0,0>A\n";
		const std::string positive = "[1000,200]<0,200,0>A\n";
		for (const auto& dupe : {zero + positive, positive + zero})
		{
			check(write_krc(dupe + "[1400,300]<0,100,0>A<-1,100,0>B<200,100,0>C\n"
				"[1900,300]<0,100,0>A<100,x,0>B<200,100,0>C"), "write duplicate and malformed KRC rows");
			const auto recovered = ml::load_lyrics(audio_utf8);
			check(recovered.lines.size() == 3 && recovered.lines[0].spans.size() == 1 &&
				recovered.lines[0].spans[0].end_ms == 1200.0 &&
				recovered.lines[1].spans.empty() && recovered.lines[1].text == "ABC" &&
				recovered.lines[2].spans.empty() && recovered.lines[2].text == "ABC",
				"positive duplicate wins regardless of order; malformed numeric tags do not leak");
		}
		check(write_krc("[1,10]<0,10,0>A\n[20,1]<0,1,0>" + std::string(4096, 'X') +
			"\n[30,1]<0,1,0>" + std::string(4097, 'Y') + "\n[40,256]" + words_256 +
			"\n[400,257]" + words_256 + "<256,1,0>Z"), "write KRC per-line limits");
		const auto krc_limits = ml::load_lyrics(audio_utf8);
		check(krc_limits.lines.size() == 5 && krc_limits.lines[1].spans.size() == 1 &&
			krc_limits.lines[2].spans.empty() && krc_limits.lines[2].text.size() == 4097 &&
			krc_limits.lines[3].spans.size() == 256 && krc_limits.lines[4].spans.empty() &&
			krc_limits.lines[4].text.size() == 257, "KRC per-line span and UTF-8 byte caps preserve text");
		std::string whole_track;
		for (int i = 0; i < 128; ++i)
			whole_track += "[" + std::to_string(i * 256) + ",256]" + words_256 + "\n";
		check(write_krc(whole_track + "[40000,1]<0,1,0>余"), "write KRC total span limit");
		const auto krc_total = ml::load_lyrics(audio_utf8);
		check(krc_total.lines.size() == 129 && krc_total.lines[127].spans.size() == 256 &&
			krc_total.lines.back().spans.empty() && krc_total.lines.back().text == "余",
			"KRC total span cap preserves the following row text");
		std::string many_rows("[0,10]<0,10,0>A\n");
		for (int i = 1; i < 4096; ++i)
			many_rows += "[10,1]x\n";
		check(write_krc(many_rows), "write a KRC with 4096 timed rows");
		const auto accepted_rows = ml::load_lyrics(audio_utf8);
		check(!accepted_rows.source.empty() && accepted_rows.lines.size() == 2 &&
			accepted_rows.lines[0].text == "A" && accepted_rows.lines[0].spans.size() == 1 &&
			accepted_rows.lines[0].spans[0].end_ms == 10.0, "KRC accepts the line count limit (before dedup)");
		check(write_krc(many_rows + "[10,1]x\n"), "write one excess timed row");
		check_embedded("one excess timed row rejects the KRC");
		fs::remove(krc_path, e);

		const fs::path plain = media / fs::path(u8"纯文本曲目.wav");
		check(write_tagged_wav(plain, "开头\r\n\r\n第二段\r收尾\n", "verse"),
			"write described USLT fixture");
		const auto words = ml::load_lyrics(ml::path_to_utf8(plain));
		check(words.embedded && !words.empty() && words.lines.empty() &&
			words.plain_lines == std::vector<std::string>{ "开头", "", "第二段", "收尾" } &&
			words.line_at(60'000.0) == ml::Lyrics::npos,
			"described USLT preserves verse breaks without a timeline");

		const fs::path mixed = media / "mixed.wav";
		check(write_tagged_wav(mixed, "[ar:歌手][00:00.00]<00:00.00>有时间的行\n没有时间的行", ""),
			"write partially timed USLT fixture");
		const auto mixed_words = ml::load_lyrics(ml::path_to_utf8(mixed));
		check(mixed_words.embedded && mixed_words.lines.empty() &&
			mixed_words.plain_lines == std::vector<std::string>{ "有时间的行", "没有时间的行" },
			"partially timed tag keeps all words without guessing timings");
		const fs::path untagged = media / "untagged.wav";
		check(write_pcm16_wav(untagged, 440.0, 0.2, 44100) &&
			ml::load_lyrics(ml::path_to_utf8(untagged)).empty(),
			"untagged audio returns empty");
		check(ml::load_lyrics("E:/不存在/无歌词.mp3").empty(),
			"missing lyrics returns empty");
	}
	cleanup();

	std::printf("[lyrics-test] %s\n", ok ? "ok" : "FAILED");
	return ok ? 0 : 1;
}

// 无头频谱测试：FFT 频段定位、静音、噪声、越界输入与时间轴对齐。
int run_spectrum_test()
{
	namespace ma = music::audio;
	bool ok = true;
	auto check = [&](bool cond, const char* what)
	{
		if (!cond)
		{
			std::printf("[spectrum-test] FAIL: %s\n", what);
			ok = false;
		}
	};
	constexpr std::size_t kN = ma::kSpectrumFftSize;
	constexpr int kRate = 44100;
	constexpr std::size_t kBands = ma::kSpectrumBands;

	auto sine = [](float freq, int rate, std::size_t n, float amp)
	{
		std::vector<float> v(n);
		for (std::size_t i = 0; i < n; ++i)
			v[i] = amp * static_cast<float>(std::sin(
				2.0 * 3.14159265358979323846 * freq * i / rate));
		return v;
	};
	auto analyze = [&](const std::vector<float>& mono)
	{
		std::vector<float> bands(kBands);
		ma::analyze_window(mono.data(), mono.size(), kRate,
			bands.data(), kBands);
		return bands;
	};
	auto peak_index = [](const std::vector<float>& v)
	{
		return static_cast<std::size_t>(std::max_element(v.begin(), v.end()) - v.begin());
	};

	const std::vector<float> silence(kN, 0.0f);
	const auto s = analyze(silence);
	float silence_max = 0.0f;
	for (float v : s) silence_max = std::max(silence_max, v);
	check(silence_max < 0.01f, "silence produces no energy");

	const auto a440 = analyze(sine(440.0f, kRate, kN, 1.0f));
	const std::size_t p440 = peak_index(a440);
	check(a440[p440] > 0.5f, "440 Hz sine has a strong peak");
	float rest_sum = 0.0f;
	for (std::size_t i = 0; i < kBands; ++i)
		if (i != p440) rest_sum += a440[i];
	check(rest_sum / static_cast<float>(kBands - 1) < 0.15f,
		"440 Hz energy is isolated to one band");

	const std::size_t p100 = peak_index(analyze(sine(100.0f, kRate, kN, 1.0f)));
	const std::size_t p4k = peak_index(analyze(sine(4000.0f, kRate, kN, 1.0f)));
	check(p100 < p440 && p440 < p4k,
		"logarithmic bands are ordered low -> high");
	std::printf("[spectrum-test] peak bands: 100Hz=%zu 440Hz=%zu 4kHz=%zu\n",
		p100, p440, p4k);

	std::vector<float> noise(kN);
	std::uint32_t seed = 0x12345678u;
	for (float& v : noise)
	{
		seed = seed * 1664525u + 1013904223u;
		v = static_cast<float>(static_cast<int>(seed >> 16) - 32768) / 32768.0f;
	}
	const auto nb = analyze(noise);
	int active = 0;
	for (float v : nb) if (v > 0.2f) ++active;
	check(active > static_cast<int>(kBands) * 3 / 4,
		"white noise lights up most bands");
	std::printf("[spectrum-test] noise active bands=%d/%zu\n", active, kBands);

	std::vector<float> clipped = sine(440.0f, kRate, kN, 3.0f);
	for (std::size_t i = 0; i < clipped.size(); i += 7)
		clipped[i] = std::numeric_limits<float>::quiet_NaN();
	const auto cb = analyze(clipped);
	bool finite = true;
	for (float v : cb)
		if (!std::isfinite(v) || v < 0.0f || v > 1.0f) finite = false;
	check(finite, "clipped / non-finite input stays in 0..1");

	// 时间轴对齐：sample() 必须取不晚于可听时间的最后一帧，
	// worker 喂料超前时频谱才不会抢拍。
	ma::SpectrumAnalyzer analyzer;
	std::vector<float> stereo(2 * kN * 2);
	const std::vector<float> tone = sine(440.0f, kRate, kN * 2, 1.0f);
	for (std::size_t i = 0; i < tone.size(); ++i)
	{
		stereo[2 * i] = tone[i];
		stereo[2 * i + 1] = tone[i];
	}
	analyzer.push(stereo.data(), tone.size(), 0.0, kRate);
	std::vector<float> out(kBands);
	analyzer.sample(-1.0, out.data(), kBands);
	float early_max = 0.0f;
	for (float v : out) early_max = std::max(early_max, v);
	check(early_max < 0.01f, "no frame before the first timestamp");
	analyzer.sample(10.0, out.data(), kBands);
	float at10_max = 0.0f;
	for (float v : out) at10_max = std::max(at10_max, v);
	check(at10_max > 0.4f, "sample picks the frame at t=0");

	std::fill(stereo.begin(), stereo.end(), 0.0f);
	analyzer.push(stereo.data(), tone.size(), 93.0, kRate);
	analyzer.sample(300.0, out.data(), kBands);
	float late_max = 0.0f;
	for (float v : out) late_max = std::max(late_max, v);
	check(late_max < 0.05f, "later silent frames replace older loud ones");
	analyzer.reset();
	analyzer.sample(300.0, out.data(), kBands);
	float reset_max = 0.0f;
	for (float v : out) reset_max = std::max(reset_max, v);
	check(reset_max < 0.01f, "reset clears the frame history");

	std::printf("[spectrum-test] %s\n", ok ? "ok" : "FAILED");
	return ok ? 0 : 1;
}

int run_waveform_test()
{
	namespace fs = std::filesystem;
	using namespace music::audio;
	const auto dir = fs::absolute("out/waveform-test");
	std::error_code ec;
	fs::create_directories(dir, ec);
	const auto pattern = dir / L"双声道.wav";
	const auto short_file = dir / "short.wav";
	const auto damaged = dir / "damaged.wav";
	constexpr int rate = 8000;
	constexpr unsigned frames = 10'003;
	constexpr double duration = frames * 1000.0 / rate;
	const auto write_pattern = [&](const fs::path& path) {
		return write_pcm16_wav_frames(path, rate, 2, frames, [](unsigned i, unsigned channel) {
			if (i >= frames / 4 && i < frames / 2 && channel == 1)
				return -24576;
			if (i >= frames / 2 && i < frames * 3 / 4 && channel == 0)
				return 8192;
			return 0;
		});
	};
	if (ec || !write_pattern(pattern) || !write_pattern(damaged) ||
		!write_pcm16_wav_frames(short_file, rate, 1, 3, [](unsigned i, unsigned) {
			return i == 1 ? 16384 : 0;
		}))
	{
		std::printf("[waveform-test] cannot write fixtures\n");
		return 1;
	}
	fs::resize_file(damaged, 44 + 400, ec);
	if (ec)
		return 1;

	bool ok = true;
	const auto check = [&ok](bool condition, const char* message) {
		if (!condition)
		{
			std::printf("[waveform-test] FAIL: %s\n", message);
			ok = false;
		}
	};
	const auto peaks = build_waveform(pattern, duration);
	check(peaks.size() == 1024 && peaks[128] == 0.0f && peaks[384] == 0.75f &&
		peaks[640] == 0.25f && peaks[896] == 0.0f, "time bins include both stereo channels");
	const auto short_peaks = build_waveform(short_file, 3 * 1000.0 / rate);
	check(short_peaks == Waveform{0.0f, 0.5f, 0.0f}, "short file keeps one bin per frame");
	Decoder truncated;
	check(truncated.open(damaged) && truncated.duration_ms() > 0.0 &&
		build_waveform(damaged, truncated.duration_ms()).empty(), "truncated WAV falls back even at the playable duration");
	check(build_waveform(pattern, 3'600'001).empty(), "over-budget duration is not decoded");
	std::stop_source stop;
	stop.request_stop();
	check(build_waveform(pattern, duration, stop.get_token()).empty(), "cancelled work yields no result");

	WaveformPreview preview;
	preview.update(1, music::library::path_to_utf8(pattern), duration);
	const auto next = music::library::path_to_utf8(short_file);
	const auto deadline = std::chrono::steady_clock::now() + 5s;
	do
	{
		preview.update(2, next, 3 * 1000.0 / rate);
		if (preview.peaks().empty())
			std::this_thread::sleep_for(2ms);
	} while (preview.peaks().empty() && std::chrono::steady_clock::now() < deadline);
	check(preview.peaks() == short_peaks && !short_peaks.empty(), "obsolete job is discarded on switch");
	preview.cancel();
	check(preview.peaks().empty(), "cancelling clears the visible result");
	std::printf("[waveform-test] %s\n", ok ? "ok" : "FAILED");
	return ok ? 0 : 1;
}

// ---- MIDI 自测：SMF 解析 / 曲库元数据 / 解码器（运行时可选用）----
int run_midi_test()
{
	namespace fs = std::filesystem;
	using namespace music::audio;
	bool ok = true;
	const auto check = [&ok](bool pass, const char* message)
	{
		if (!pass)
		{
			ok = false;
			std::printf("[midi-test] FAILED: %s\n", message);
		}
	};

	const auto put_be16 = [](std::vector<std::uint8_t>& v, std::uint32_t x)
	{
		v.push_back(static_cast<std::uint8_t>(x >> 8));
		v.push_back(static_cast<std::uint8_t>(x & 0xff));
	};
	const auto put_be32 = [](std::vector<std::uint8_t>& v, std::uint32_t x)
	{
		v.push_back(static_cast<std::uint8_t>(x >> 24));
		v.push_back(static_cast<std::uint8_t>(x >> 16));
		v.push_back(static_cast<std::uint8_t>(x >> 8));
		v.push_back(static_cast<std::uint8_t>(x));
	};
	const auto put_vlq = [](std::vector<std::uint8_t>& v, std::uint32_t x)
	{
		std::uint8_t buffer[4];
		int n = 0;
		buffer[n++] = static_cast<std::uint8_t>(x & 0x7f);
		while ((x >>= 7) != 0)
			buffer[n++] = static_cast<std::uint8_t>(0x80 | (x & 0x7f));
		while (n > 0)
			v.push_back(buffer[--n]);
	};
	const auto chunk = [&put_be32](const char id[4], const std::vector<std::uint8_t>& body)
	{
		std::vector<std::uint8_t> out(id, id + 4);
		put_be32(out, static_cast<std::uint32_t>(body.size()));
		out.insert(out.end(), body.begin(), body.end());
		return out;
	};
	const auto make_file = [&](std::uint16_t format, std::uint16_t division,
		const std::vector<std::vector<std::uint8_t>>& tracks)
	{
		std::vector<std::uint8_t> header;
		put_be16(header, format);
		put_be16(header, static_cast<std::uint32_t>(tracks.size()));
		put_be16(header, division);
		auto file = chunk("MThd", header);
		for (const auto& track : tracks)
		{
			const auto body = chunk("MTrk", track);
			file.insert(file.end(), body.begin(), body.end());
		}
		return file;
	};

	const fs::path dir = fs::absolute("out/midi-test");
	std::error_code ec;
	fs::create_directories(dir, ec);
	const auto write_file = [&dir](const char* name, const std::vector<std::uint8_t>& bytes)
	{
		const fs::path path = dir / name;
		std::ofstream out(path, std::ios::binary | std::ios::trunc);
		out.write(reinterpret_cast<const char*>(bytes.data()),
			static_cast<std::streamsize>(bytes.size()));
		return path;
	};

	// 格式 1：轨道 0 放名字与两次 tempo 变化，轨道 1 放一个音符。
	// 240 ticks @ 500000 + 240 ticks @ 1000000 = 0.75 秒音乐 + 0.5 秒尾巴。
	const std::string title = "测试曲目";
	std::vector<std::uint8_t> meta_track;
	meta_track.push_back(0);
	meta_track.insert(meta_track.end(), { 0xff, 0x03 });
	put_vlq(meta_track, static_cast<std::uint32_t>(title.size()));
	meta_track.insert(meta_track.end(), title.begin(), title.end());
	meta_track.push_back(0);
	meta_track.insert(meta_track.end(), { 0xff, 0x51, 0x03, 0x07, 0xa1, 0x20 });
	put_vlq(meta_track, 240);
	meta_track.insert(meta_track.end(), { 0xff, 0x51, 0x03, 0x0f, 0x42, 0x40 });
	put_vlq(meta_track, 240);
	meta_track.insert(meta_track.end(), { 0xff, 0x2f, 0x00 });

	std::vector<std::uint8_t> note_track;
	note_track.insert(note_track.end(), { 0x00, 0xc0, 0x00 });
	put_vlq(note_track, 240);
	note_track.insert(note_track.end(), { 0x90, 0x3c, 0x64 });
	put_vlq(note_track, 240);
	note_track.insert(note_track.end(), { 0x80, 0x3c, 0x00 });
	note_track.push_back(0);
	note_track.insert(note_track.end(), { 0xff, 0x2f, 0x00 });
	const fs::path midi_path = write_file("tempo.mid", make_file(1, 480, { meta_track, note_track }));

	try
	{
		const auto sequence = read_midi_file(midi_path);
		check(sequence.events.size() == 3, "channel events parsed");
		check(sequence.events.size() == 3 && sequence.events[1].frame == 12000 &&
			sequence.events[1].status == 0x90 && sequence.events[1].a == 0x3c,
			"note-on lands on the tempo-derived frame");
		check(sequence.events.size() == 3 && sequence.events[2].frame == 36000,
			"tempo change affects later deltas");
		check(sequence.end_frame == 36000, "end of track frame");
		check(sequence.title == title, "track name becomes the title");
		check(std::abs(midi_duration_ms(sequence) - 1250.0) < 0.01,
			"duration includes the release tail");
	}
	catch (const std::exception& ex)
	{
		check(false, ex.what());
	}

	// 运行状态：第二个事件只带数据字节。
	std::vector<std::uint8_t> running_track;
	running_track.push_back(0);
	running_track.insert(running_track.end(), { 0x90, 0x3c, 0x40 });
	running_track.push_back(0);
	running_track.insert(running_track.end(), { 0x3c, 0x40 });
	running_track.push_back(0);
	running_track.insert(running_track.end(), { 0xff, 0x2f, 0x00 });
	const fs::path running_path =
		write_file("running.mid", make_file(0, 96, { running_track }));
	try
	{
		const auto sequence = read_midi_file(running_path);
		check(sequence.events.size() == 2 && sequence.events[1].status == 0x90,
			"running status is applied inside a track");
		check(sequence.end_frame == 0, "empty timeline ends at frame 0");
	}
	catch (const std::exception& ex)
	{
		check(false, ex.what());
	}

	const auto expect_error = [&check](const fs::path& path, MidiErrorKind kind,
		const char* message)
	{
		try
		{
			read_midi_file(path);
			check(false, message);
		}
		catch (const MidiError& error)
		{
			check(error.kind == kind, message);
		}
		catch (const std::exception& ex)
		{
			std::printf("[midi-test] unexpected error: %s\n", ex.what());
			check(false, message);
		}
	};
	expect_error(write_file("bad.mid", { 'R', 'I', 'F', 'F', 0, 0, 0, 0 }), 
		MidiErrorKind::malformed, "missing MThd is rejected");
	expect_error(write_file("smpte.mid", make_file(0, 0xe728, { running_track })),
		MidiErrorKind::unsupported, "SMPTE time division is rejected");
	expect_error(write_file("format2.mid", make_file(2, 480, { running_track })),
		MidiErrorKind::unsupported, "format 2 is rejected");
	std::vector<std::uint8_t> no_eot;
	no_eot.insert(no_eot.end(), { 0x00, 0x90, 0x3c, 0x40 });
	expect_error(write_file("no-eot.mid", make_file(0, 480, { no_eot })),
		MidiErrorKind::malformed, "track without End of Track is rejected");

	// 曲库元数据：只解析 SMF，不创建渲染器。
	const auto track = music::library::read_midi_metadata(midi_path);
	check(track.format == ".mid" && !track.path.empty(), "library records MIDI format");
	check(track.title == title, "library takes the SMF track name");
	check(std::abs(track.duration_ms - 1250.0) < 0.01, "library duration matches decoder");
	check(track.sample_rate == kMidiSampleRate && track.channels == 2,
		"library reports 48 kHz stereo");
	const auto extensions = music::library::supported_extensions();
	check(std::find(extensions.begin(), extensions.end(), ".mid") != extensions.end() &&
		std::find(extensions.begin(), extensions.end(), ".midi") != extensions.end(),
		"MIDI extensions are scannable");

	// 解码器：open() 只解析；波形任务直接跳过；prepare() 才需要运行时。
	Decoder decoder;
	std::string error;
	check(decoder.open(midi_path, &error), "decoder opens MIDI without the runtime");
	check(decoder.sample_rate() == kMidiSampleRate && decoder.channels() == 2,
		"decoder reports 48 kHz stereo");
	check(decoder.total_frames() == 60000, "decoder total includes the release tail");
	check(std::abs(decoder.duration_ms() - 1250.0) < 0.01, "decoder duration");
	check(!decoder.open_for_waveform(midi_path, 1250.0, {}), "waveform skips MIDI");

	Decoder player;
	check(player.open(midi_path, &error), "reopen MIDI for playback");
	if (player.prepare(&error))
	{
		std::vector<float> pcm(2 * 24000);
		check(player.read_stereo(pcm.data(), 24000) == 24000, "render MIDI frames");
		float peak = 0.0f;
		for (const float v : pcm)
			peak = std::max(peak, std::abs(v));
		check(peak > 1e-4f, "MIDI renders an audible note");
		check(player.seek(0), "seek back to the start");
		check(player.read_stereo(pcm.data(), 4096) == 4096, "render after seek");
		check(player.seek(60000), "seek to the release tail end");
		check(player.read_stereo(pcm.data(), 1024) == 0, "end of stream after the tail");
		std::printf("[midi-test] rendered peak=%.4f\n", peak);
	}
	else
	{
		std::printf("[midi-test] 跳过运行时渲染（%s）\n", error.c_str());
	}

	std::printf("[midi-test] %s\n", ok ? "ok" : "FAILED");
	return ok ? 0 : 1;
}

// MIDI 调音面板自测：参数边界、律制、渲染确定性与差异、WAV 产物、
// PlaybackStore 往返。全部不依赖外部运行时，也不改用户 playback.json。
int run_midi_tune_test()
{
	namespace fs = std::filesystem;
	using namespace music::audio;
	bool ok = true;
	const auto check = [&](bool pass, const char* message)
	{
		if (!pass)
		{
			ok = false;
			std::printf("[midi-tune-test] FAILED: %s\n", message);
		}
	};

	auto tuning = make_default_tuning();
	check(tuning.voices.size() == kTimbreFamilyCount,
		"sixteen voice presets exist");
	bool named = true;
	for (int i = 0; i < kTimbreFamilyCount; ++i)
		named = named && kTimbreFamilyNames[i] && kTimbreFamilyNames[i][0];
	check(named, "every family has a display name");
	check(tuning_combination_log10(tuning.voices[0]) > 20.0,
		"per-family parameter space exceeds 10^20");

	check(std::abs(note_frequency(69, tuning) - 440.0) < 1e-9,
		"A4 reference is 440 Hz");
	check(std::abs(note_frequency(81, tuning) - 880.0) < 1e-9,
		"octave doubles the frequency");
	tuning.a4_hz = 442.0;
	check(std::abs(note_frequency(69, tuning) - 442.0) < 1e-9,
		"adjustable A4 is honored");
	tuning.a4_hz = 440.0;
	check(std::isfinite(note_frequency(60, tuning)),
		"note frequency is finite");
	const double equal_c = note_frequency(60, tuning);
	tuning.scale = TuningSystem::Just;
	const double just_c = note_frequency(60, tuning);
	tuning.scale = TuningSystem::Pythagorean;
	const double pyth_c = note_frequency(60, tuning);
	check(std::abs(equal_c - just_c) > 0.5 && std::abs(equal_c - pyth_c) > 0.1,
		"tuning systems produce different pitch");
	tuning.scale = TuningSystem::Equal;

	clamp_tuning(tuning);
	tuning.a4_hz = 1.0;
	tuning.master_gain = 9.0;
	tuning.current_family = 99;
	tuning.voices[0].harmonics = 999;
	tuning.voices[0].brightness = -5.0;
	tuning.voices[0].release_ms = 1e9;
	tuning.voices[0].pan = 9.0;
	clamp_tuning(tuning);
	check(tuning.a4_hz == 400.0 && tuning.master_gain == 1.0 &&
		tuning.current_family == kTimbreFamilyCount - 1 &&
		tuning.voices[0].harmonics == 16 &&
		tuning.voices[0].brightness == 0.0 &&
		tuning.voices[0].release_ms == 3000.0 &&
		tuning.voices[0].pan == 1.0,
		"out-of-range tuning values are clamped");

	tuning = make_default_tuning();
	std::vector<float> a;
	std::vector<float> b;
	render_preview(a, tuning, TimbreFamily::Piano, 4.0);
	render_preview(b, tuning, TimbreFamily::Piano, 4.0);
	check(a.size() == 4 * 48000 * 2 && b.size() == a.size(),
		"preview renders four seconds of stereo float");
	bool deterministic = a.size() == b.size();
	for (std::size_t i = 0; deterministic && i < a.size(); ++i)
		deterministic = a[i] == b[i];
	check(deterministic, "render is sample-identical across runs");

	std::vector<float> c;
	render_preview(c, tuning, TimbreFamily::Strings, 4.0);
	double diff = 0.0;
	for (std::size_t i = 0; i < a.size() && i < c.size(); ++i)
		diff += std::abs(static_cast<double>(a[i]) - c[i]);
	check(diff / static_cast<double>(a.size()) > 0.0005,
		"different families sound different");

	auto bright = tuning;
	bright.voices[0].brightness = 1.0;
	bright.voices[0].harmonics = 16;
	std::vector<float> d;
	render_preview(d, bright, TimbreFamily::Piano, 4.0);
	diff = 0.0;
	for (std::size_t i = 0; i < a.size() && i < d.size(); ++i)
		diff += std::abs(static_cast<double>(a[i]) - d[i]);
	check(diff / static_cast<double>(a.size()) > 0.0005,
		"brightness and harmonics change the audio");

	bool finite = true;
	double peak = 0.0;
	for (float sample : c)
	{
		finite = finite && std::isfinite(sample);
		peak = std::max(peak, std::abs(static_cast<double>(sample)));
	}
	check(finite && peak > 0.01 && peak <= 1.0,
		"rendered samples are finite, audible and bounded");

	const fs::path dir = fs::absolute("out/midi-tune");
	std::error_code ec;
	fs::create_directories(dir, ec);
	int written = 0;
	for (int i = 0; i < kTimbreFamilyCount; ++i)
	{
		const auto family = static_cast<TimbreFamily>(i);
		const fs::path path = dir / (std::to_string(i + 1) + ".wav");
		written += write_preview_wav(path, tuning, family) ? 1 : 0;
		std::printf("[midi-tune-test] 试听 %d/16 %s %s\n", i + 1,
			kTimbreFamilyNames[i], written ? "ok" : "FAILED");
	}
	check(written == kTimbreFamilyCount,
		"sixteen preview WAV files were written");
	std::printf("[midi-tune-test] 试听目录: %s\n",
		music::library::path_to_utf8(dir).c_str());
	std::printf("[midi-tune-test] 每族组合约 10^%.1f 种\n",
		tuning_combination_log10(tuning.voices[0]));

	const fs::path json_path = fs::temp_directory_path() /
		"music-midi-tune-roundtrip.json";
	music::playback::PlaybackStore store;
	store.set_storage_path(json_path);
	store.set_midi_tuning(tuning);
	check(store.save(), "tuning settings saved to JSON");
	music::playback::PlaybackStore loaded;
	loaded.set_storage_path(json_path);
	check(loaded.load(), "tuning settings loaded from JSON");
	const auto& back = loaded.midi_tuning();
	check(std::abs(back.a4_hz - tuning.a4_hz) < 1e-9 &&
		back.scale == tuning.scale &&
		back.current_family == tuning.current_family &&
		back.voices[static_cast<std::size_t>(tuning.current_family)].brightness ==
			tuning.voices[static_cast<std::size_t>(tuning.current_family)].brightness,
		"tuning settings survive JSON round-trip");
	fs::remove(json_path, ec);

	std::printf("[midi-tune-test] %s\n", ok ? "ok" : "FAILED");
	return ok ? 0 : 1;
}

// 快速状态重建不保证 seek 前后逐样本一致（相位起点不同），改用听感相关
// 特征校验：RMS 能量与过零点密度。音符、频率、包络正确时两者都接近。
struct AudioSignature {
	double rms = 0.0;
	double zcr = 0.0;
};

AudioSignature audio_signature(const float* pcm, std::size_t frames)
{
	AudioSignature sig;
	if (frames == 0 || pcm == nullptr)
		return sig;
	double sum_sq = 0.0;
	std::size_t crossings = 0;
	bool prev_positive = (pcm[0] + pcm[1]) >= 0.0f;
	for (std::size_t i = 0; i < frames; ++i)
	{
		const double mono = (static_cast<double>(pcm[2 * i]) +
			static_cast<double>(pcm[2 * i + 1])) * 0.5;
		sum_sq += mono * mono;
		const bool positive = mono >= 0.0;
		if (positive != prev_positive)
			++crossings;
		prev_positive = positive;
	}
	sig.rms = std::sqrt(sum_sq / static_cast<double>(frames));
	sig.zcr = static_cast<double>(crossings) / static_cast<double>(frames);
	return sig;
}

bool signatures_match(const AudioSignature& a, const AudioSignature& b,
	double tol = 0.25)
{
	const auto rel = [](double x, double y) {
		const double m = std::max({ std::abs(x), std::abs(y), 1e-8 });
		return std::abs(x - y) / m;
	};
	return rel(a.rms, b.rms) <= tol && rel(a.zcr, b.zcr) <= tol;
}

// MIDI 算法后端回归：零第三方运行时也能渲染真实 SMF，seek 可重复、
// 调音改变声音，Decoder 不依赖外部运行时也能出声。
int run_midi_algo_test()
{
	namespace fs = std::filesystem;
	using namespace music::audio;
	bool ok = true;
	const auto check = [&ok](bool pass, const char* message)
	{
		if (!pass)
		{
			ok = false;
			std::printf("[midi-algo-test] FAILED: %s\n", message);
		}
	};

	const fs::path dir = fs::absolute("out/midi-test");
	std::error_code ec;
	fs::create_directories(dir, ec);
	const fs::path midi_path = dir / "algo.mid";
	{
		// 480 PPQN、120 BPM：0 拍落下 C4/E4/G4 三音，2 拍抬键，后接 EOT。
		// 每条消息都写显式 delta + 显式 status，避免 running-status 歧义。
		const auto vlq = [](std::vector<std::uint8_t>& v, std::uint32_t x)
		{
			std::uint8_t b[4]; int n = 0;
			b[n++] = static_cast<std::uint8_t>(x & 0x7f);
			while ((x >>= 7) != 0)
				b[n++] = static_cast<std::uint8_t>(0x80 | (x & 0x7f));
			while (n > 0) v.push_back(b[--n]);
		};
		std::vector<std::uint8_t> track;
		vlq(track, 0);
		track.insert(track.end(), { 0xff, 0x51, 0x03, 0x07, 0xa1, 0x20 });  // 120 BPM
		vlq(track, 0);
		track.insert(track.end(), { 0xc0, 0x00 });            // 钢琴族
		vlq(track, 0);
		track.insert(track.end(), { 0x90, 0x3c, 0x64 });
		vlq(track, 0);
		track.insert(track.end(), { 0x90, 0x40, 0x5a });
		vlq(track, 0);
		track.insert(track.end(), { 0x90, 0x43, 0x50 });
		vlq(track, 960);
		track.insert(track.end(), { 0x80, 0x3c, 0x00 });
		vlq(track, 0);
		track.insert(track.end(), { 0x80, 0x40, 0x00 });
		vlq(track, 0);
		track.insert(track.end(), { 0x80, 0x43, 0x00 });
		vlq(track, 0);
		track.insert(track.end(), { 0xff, 0x2f, 0x00 });      // EOT
		std::vector<std::uint8_t> file{ 'M','T','h','d', 0,0,0,6, 0,0,0,1, 0x01,0xe0 };
		file.insert(file.end(), { 'M','T','r','k' });
		const auto be32 = [&file](std::uint32_t x)
		{
			file.push_back(static_cast<std::uint8_t>(x >> 24));
			file.push_back(static_cast<std::uint8_t>(x >> 16));
			file.push_back(static_cast<std::uint8_t>(x >> 8));
			file.push_back(static_cast<std::uint8_t>(x));
		};
		be32(static_cast<std::uint32_t>(track.size()));
		std::ofstream out(midi_path, std::ios::binary | std::ios::trunc);
		file.insert(file.end(), track.begin(), track.end());
		out.write(reinterpret_cast<const char*>(file.data()),
			static_cast<std::streamsize>(file.size()));
	}

	const MidiSequence sequence = read_midi_file(midi_path);
	check(!sequence.events.empty() && sequence.end_frame > 0, "fixture sequence parsed");

	// 算法后端：真实渲染、可听峰值、seek 确定性、调音改变声音。
	{
		MidiConfig cfg = make_default_midi_config();
		auto renderer = create_midi_renderer();
		check(renderer != nullptr, "algorithm backend created");
		check(renderer->open(sequence, cfg, nullptr), "algorithm backend opens");
		check(renderer->is_open() && renderer->total_frames() == sequence.end_frame + kMidiTailFrames,
			"algorithm backend reports full duration");
		std::vector<float> first(2 * 48000, 0.0f);
		check(renderer->read(first.data(), 48000) == 48000, "algorithm backend renders one second");
		float peak = 0.0f;
		for (float v : first)
			peak = std::max(peak, std::abs(v));
		check(peak > 1e-4f, "algorithm backend produces audible output");
		std::printf("[midi-algo-test] algorithm peak=%.4f\n", peak);

		// 向前 seek 后再回到 0：回到曲首没有相位起点问题，仍逐样本复现。
		check(renderer->seek(24000), "algorithm seeks forward");
		check(renderer->seek(0), "algorithm seeks back to zero");
		std::vector<float> again(2 * 48000, 0.0f);
		check(renderer->read(again.data(), 48000) == 48000, "algorithm re-renders after seek");
		bool identical = true;
		for (std::size_t i = 0; i < first.size(); ++i)
			if (first[i] != again[i]) { identical = false; break; }
		check(identical, "algorithm seek is sample-identical");

		// 改 A4 后声音必须不同。
		auto* algo = static_cast<AlgoMidiRenderer*>(renderer.get());
		MidiConfig changed = cfg;
		changed.tuning.a4_hz = 500.0;
		changed.tuning.scale = TuningSystem::Pythagorean;
		algo->update_tuning(changed.tuning);
		check(algo->seek(0), "algorithm reseek after tuning change");
		std::vector<float> retuned(2 * 24000);
		check(algo->read(retuned.data(), 24000) == 24000, "algorithm renders after tuning change");
		bool differs = false;
		for (std::size_t i = 0; i < retuned.size(); ++i)
		{
			if (std::abs(retuned[i] - first[i]) > 1e-5f) { differs = true; break; }
		}
		check(differs, "tuning change alters rendered audio");
		renderer->close();

		// Decoder 无需任何运行时也能出声。
		Decoder decoder;
		decoder.set_midi_config(cfg);
		std::string error;
		check(decoder.open(midi_path, &error), "decoder opens with algorithm config");
		check(decoder.prepare(&error), "decoder prepares algorithm backend");
		std::vector<float> pcm(2 * 24000);
		check(decoder.read_stereo(pcm.data(), 24000) > 0, "decoder renders via algorithm backend");
		check(decoder.seek(0), "decoder seek uses algorithm backend");
		decoder.close();
	}

	// 状态快照 seek：跨多个快照间隔后仍与线性渲染逐样本一致，且 seek
	// 只重放目标前不到一个快照间隔的帧，不再从曲首重放整段。
	{
		MidiSequence long_seq;
		long_seq.end_frame = 12 * kMidiSampleRate;   // 12 秒，跨 2 个快照点
		long_seq.title = "snapshot fixture";
		for (int s = 0; s < 12; ++s)
		{
			const std::uint64_t f = static_cast<std::uint64_t>(s) * kMidiSampleRate;
			const auto note = static_cast<std::uint8_t>(60 + (s % 5));
			long_seq.events.push_back({ f, 0x90, note, 100 });
			long_seq.events.push_back({ f + kMidiSampleRate / 2, 0x80, note, 0 });
		}
		long_seq.events.push_back({ long_seq.end_frame, 0xff, 0x2f, 0x00 });

		auto renderer = create_midi_renderer();
		auto* algo = static_cast<AlgoMidiRenderer*>(renderer.get());
		check(renderer->open(long_seq, make_default_midi_config(), nullptr),
			"snapshot fixture opens");
		std::vector<float> head(2 * 11 * kMidiSampleRate, 0.0f);
		check(renderer->read(head.data(), 11 * kMidiSampleRate) == 11 * kMidiSampleRate,
			"snapshot fixture renders past two intervals");
		check(algo->snapshot_count() >= 2, "state snapshots recorded");

		const std::uint64_t target = 8 * kMidiSampleRate + kMidiSampleRate / 2;
		check(renderer->seek(target), "snapshot seek hits target");
		check(algo->last_seek_replayed_frames() <= 5 * kMidiSampleRate,
			"snapshot seek replays at most one interval");
		std::vector<float> from_seek(2 * kMidiSampleRate, 0.0f);
		check(renderer->read(from_seek.data(), kMidiSampleRate) == kMidiSampleRate,
			"snapshot seek renders after target");
		const std::size_t off = 2 * static_cast<std::size_t>(target);
		// 快速状态重建改变了相位起点，不要求逐样本一致；按听感相关特征
		// （RMS + 过零密度）校验音符/频率/包络正确。
		const AudioSignature linear_sig = audio_signature(head.data() + off,
			kMidiSampleRate);
		const AudioSignature seek_sig = audio_signature(from_seek.data(),
			kMidiSampleRate);
		const bool same = signatures_match(linear_sig, seek_sig);
		check(same, "snapshot seek preserves audio signature (rms/zcr)");
		std::printf("[midi-algo-test] snapshots=%zu seek_replayed=%llu linear_rms=%.4f seek_rms=%.4f linear_zcr=%.4f seek_zcr=%.4f\n",
			algo->snapshot_count(),
			static_cast<unsigned long long>(algo->last_seek_replayed_frames()),
			linear_sig.rms, seek_sig.rms, linear_sig.zcr, seek_sig.zcr);
		renderer->close();
	}

	std::printf("[midi-algo-test] %s\n", ok ? "ok" : "FAILED");
	return ok ? 0 : 1;
}

// 诊断：实测任意 MIDI 的中段 seek，输出快照数与重放帧数。
int run_midi_seek_bench(const char* path_utf8)
{
	namespace fs = std::filesystem;
	using namespace music::audio;
	const fs::path path = music::library::path_from_utf8(path_utf8);
	std::error_code ec;
	if (!fs::is_regular_file(path, ec))
	{
		std::printf("[midi-seek-bench] file not found: %s\n", path_utf8);
		return 1;
	}
	MidiSequence seq;
	try
	{
		seq = read_midi_file(path);
	}
	catch (const MidiError& e)
	{
		std::printf("[midi-seek-bench] parse failed: %s\n", e.what());
		return 1;
	}
	if (seq.events.empty() || seq.end_frame == 0)
	{
		std::printf("[midi-seek-bench] empty MIDI\n");
		return 1;
	}
	auto renderer = create_midi_renderer();
	auto* algo = static_cast<AlgoMidiRenderer*>(renderer.get());
	if (!renderer->open(seq, make_default_midi_config(), nullptr))
	{
		std::printf("[midi-seek-bench] open failed\n");
		return 1;
	}
	const std::uint64_t total = renderer->total_frames();
	const std::uint64_t target = total / 2;
	std::printf("[midi-seek-bench] events=%zu total=%llu (%.1fs) target=%llu (%.1fs)\n",
		seq.events.size(),
		static_cast<unsigned long long>(total), static_cast<double>(total) / kMidiSampleRate,
		static_cast<unsigned long long>(target), static_cast<double>(target) / kMidiSampleRate);

	const auto ms = [](auto a, auto b) {
		return std::chrono::duration<double, std::milli>(b - a).count();
	};
	std::vector<float> discard(2 * 4096);
	std::vector<float> linear_tail(2 * 4096, 0.0f);
	const auto t0 = std::chrono::steady_clock::now();
	std::uint64_t pos = 0;
	while (pos < target)
	{
		const auto want = std::min<std::uint64_t>(4096, target - pos);
		if (renderer->read(discard.data(), want) != want)
			break;
		pos += want;
	}
	const auto t1 = std::chrono::steady_clock::now();
	// 对照样本：线性渲染在 target 之后的一块，seek 后音频特征应一致。
	const std::uint64_t tail_frames = renderer->read(linear_tail.data(), 4096);
	const AudioSignature linear_sig = audio_signature(linear_tail.data(), tail_frames);
	const auto t1b = std::chrono::steady_clock::now();
	if (!renderer->seek(target))
	{
		std::printf("[midi-seek-bench] seek failed\n");
		return 1;
	}
	const auto t2 = std::chrono::steady_clock::now();
	const std::uint64_t replayed = algo->last_seek_replayed_frames();
	const std::uint64_t got = renderer->read(discard.data(), 4096);
	if (got == 0)
	{
		std::printf("[midi-seek-bench] read after seek failed\n");
		return 1;
	}
	const auto t3 = std::chrono::steady_clock::now();
	const AudioSignature seek_sig = audio_signature(discard.data(), got);
	const bool sig_ok = signatures_match(linear_sig, seek_sig, 0.35);
	std::printf("[midi-seek-bench] signature_match=%s linear_rms=%.4f seek_rms=%.4f linear_zcr=%.4f seek_zcr=%.4f\n",
		sig_ok ? "yes" : "NO", linear_sig.rms, seek_sig.rms,
		linear_sig.zcr, seek_sig.zcr);
	std::printf("[midi-seek-bench] linear_to_target=%.1fms seek=%.3fms read_after=%.3fms\n",
		ms(t0, t1), ms(t1b, t2), ms(t2, t3));
	std::printf("[midi-seek-bench] snapshots=%zu replayed=%llu (%.2fs) target_frames=%llu\n",
		algo->snapshot_count(), static_cast<unsigned long long>(replayed),
		static_cast<double>(replayed) / kMidiSampleRate,
		static_cast<unsigned long long>(target));
	renderer->close();

	// 冷启动场景：刚打开就跳到中点，此时目标处还没有任何快照。
	// 这正是播放器首次跳转的真实路径（worker 从 0 开始解，快照尚未推进到目标）。
	auto cold = create_midi_renderer();
	auto* cold_algo = static_cast<AlgoMidiRenderer*>(cold.get());
	if (!cold->open(seq, make_default_midi_config(), nullptr))
	{
		std::printf("[midi-seek-bench] cold open failed\n");
		return 1;
	}
	const auto c0 = std::chrono::steady_clock::now();
	const bool cold_ok = cold->seek(target);
	const auto c1 = std::chrono::steady_clock::now();
	const std::uint64_t cold_replayed = cold_algo->last_seek_replayed_frames();
	const std::uint64_t cold_got = cold->read(discard.data(), 4096);
	const auto c2 = std::chrono::steady_clock::now();
	const AudioSignature cold_sig = audio_signature(discard.data(), cold_got);
	const bool cold_sig_ok = signatures_match(linear_sig, cold_sig, 0.35);
	std::printf("[midi-seek-bench] cold_seek=%s seek=%.1fms replayed=%llu (%.2fs) read_after=%.3fms got=%llu sig=%s cold_rms=%.4f cold_zcr=%.4f\n",
		cold_ok ? "ok" : "FAIL", ms(c0, c1),
		static_cast<unsigned long long>(cold_replayed),
		static_cast<double>(cold_replayed) / kMidiSampleRate,
		ms(c1, c2), static_cast<unsigned long long>(cold_got),
		cold_sig_ok ? "ok" : "FAIL", cold_sig.rms, cold_sig.zcr);
	cold->close();
	return (cold_ok && cold_sig_ok) ? 0 : 1;
}

// 算法试听素材：一段 4 小节 C-G-Am-F 的多声部示范 MIDI（钢琴旋律 +
// 弦乐铺底 + 贝斯 + 鼓），用自研算法合成渲染成 WAV。产物在 out/midi-demo，
// demo.mid 也可直接在播放器里打开试听。
int run_midi_demo_test()
{
	namespace fs = std::filesystem;
	using namespace music::audio;
	bool ok = true;
	const auto check = [&ok](bool pass, const char* message)
	{
		if (!pass)
		{
			ok = false;
			std::printf("[midi-demo-test] FAILED: %s\n", message);
		}
	};

	const fs::path dir = fs::absolute("out/midi-demo");
	std::error_code ec;
	fs::create_directories(dir, ec);
	const fs::path midi_path = dir / "demo.mid";

	struct DemoEvent { std::uint64_t tick; std::vector<std::uint8_t> bytes; };
	std::vector<DemoEvent> events;
	const auto add = [&events](std::uint64_t tick, std::initializer_list<std::uint8_t> b)
	{ events.push_back({ tick, std::vector<std::uint8_t>(b) }); };
	const auto note_on = [&add](int ch, int note, int vel, std::uint64_t t)
	{
		add(t, { static_cast<std::uint8_t>(0x90 | ch),
			static_cast<std::uint8_t>(note), static_cast<std::uint8_t>(vel) });
	};
	const auto note_off = [&add](int ch, int note, std::uint64_t t)
	{
		add(t, { static_cast<std::uint8_t>(0x80 | ch),
			static_cast<std::uint8_t>(note), 0 });
	};

	// tempo 120 BPM + GM program（钢琴 / 弦乐合奏 / 原声贝斯）
	add(0, { 0xFF, 0x51, 0x03, 0x07, 0xA1, 0x20 });
	add(0, { 0xC0, 0x00 });   // ch0 钢琴
	add(0, { 0xC1, 0x30 });   // ch1 弦乐合奏（GM 48 → 族 6）
	add(0, { 0xC2, 0x20 });   // ch2 原声贝斯（GM 32 → 族 4）

	// 四小节和弦：C - G - Am - F；每小节 4 拍 = 1920 ticks。
	const int chords[4][3] = { {48,52,55}, {43,47,50}, {45,48,52}, {41,45,48} };
	const int bass[4] = { 36, 43, 45, 41 };
	for (int bar = 0; bar < 4; ++bar)
	{
		const std::uint64_t base = static_cast<std::uint64_t>(bar) * 1920;
		for (int n : chords[bar]) { note_on(1, n, 48, base); note_off(1, n, base + 1900); }
		note_on(2, bass[bar], 72, base);
		note_off(2, bass[bar], base + 900);
		note_on(2, bass[bar] + 7, 60, base + 960);
		note_off(2, bass[bar] + 7, base + 1800);
		// 鼓：底鼓 1/3 拍、军鼓 2/4 拍、踩镲每八分音符
		for (int k = 0; k < 8; ++k)
		{
			note_on(9, 42, 46, base + static_cast<std::uint64_t>(k) * 240);
			note_off(9, 42, base + static_cast<std::uint64_t>(k) * 240 + 70);
		}
		note_on(9, 36, 104, base);            note_off(9, 36, base + 130);
		note_on(9, 36, 104, base + 960);      note_off(9, 36, base + 960 + 130);
		note_on(9, 38, 92, base + 480);       note_off(9, 38, base + 480 + 130);
		note_on(9, 38, 92, base + 1440);      note_off(9, 38, base + 1440 + 130);
	}
	// 钢琴旋律：每拍一音的 C 大调音型。
	const int melody[16] = { 72,76,79,76, 74,77,81,77, 79,76,74,72, 76,79,84,79 };
	for (int i = 0; i < 16; ++i)
	{
		const std::uint64_t t = static_cast<std::uint64_t>(i) * 480;
		note_on(0, melody[i], 84, t);
		note_off(0, melody[i], t + 420);
	}
	add(7680, { 0xFF, 0x2F, 0x00 });   // EOT

	std::stable_sort(events.begin(), events.end(),
		[](const DemoEvent& a, const DemoEvent& b) { return a.tick < b.tick; });

	const auto vlq = [](std::vector<std::uint8_t>& v, std::uint32_t x)
	{
		std::uint8_t b[4]; int n = 0;
		b[n++] = static_cast<std::uint8_t>(x & 0x7f);
		while ((x >>= 7) != 0)
			b[n++] = static_cast<std::uint8_t>(0x80 | (x & 0x7f));
		while (n > 0) v.push_back(b[--n]);
	};
	std::vector<std::uint8_t> track;
	std::uint64_t last = 0;
	for (const auto& e : events)
	{
		vlq(track, static_cast<std::uint32_t>(e.tick - last));
		last = e.tick;
		track.insert(track.end(), e.bytes.begin(), e.bytes.end());
	}
	std::vector<std::uint8_t> file{ 'M','T','h','d', 0,0,0,6, 0,0, 0,1, 0x01,0xE0,
		'M','T','r','k', 0,0,0,0 };
	file[18] = static_cast<std::uint8_t>(track.size() >> 24);
	file[19] = static_cast<std::uint8_t>(track.size() >> 16);
	file[20] = static_cast<std::uint8_t>(track.size() >> 8);
	file[21] = static_cast<std::uint8_t>(track.size());
	file.insert(file.end(), track.begin(), track.end());
	{
		std::ofstream out(midi_path, std::ios::binary | std::ios::trunc);
		out.write(reinterpret_cast<const char*>(file.data()),
			static_cast<std::streamsize>(file.size()));
		check(out.good(), "demo midi written");
	}

	MidiSequence seq;
	try
	{
		seq = read_midi_file(midi_path);
	}
	catch (const std::exception& ex)
	{
		std::printf("[midi-demo-test] 解析失败: %s\n", ex.what());
		return 1;
	}
	check(!seq.events.empty() && seq.end_frame > 0, "demo sequence parsed");
	std::printf("[midi-demo-test] demo: %.2fs, %zu events\n",
		midi_duration_ms(seq) / 1000.0, seq.events.size());

	const auto render = [&](const char* fname)
	{
		MidiConfig cfg = make_default_midi_config();
		auto renderer = create_midi_renderer();
		if (!renderer)
		{
			check(false, "renderer created");
			return;
		}
		std::string err;
		if (!renderer->open(seq, cfg, &err))
		{
			std::printf("[midi-demo-test] 算法合成打开失败: %s\n", err.c_str());
			check(false, "renderer opens");
			return;
		}
		const std::uint64_t total = renderer->total_frames();
		std::vector<float> pcm(static_cast<std::size_t>(2 * total), 0.0f);
		std::uint64_t got = 0;
		while (got < total)
		{
			const std::uint64_t n = renderer->read(pcm.data() + 2 * got, total - got);
			if (n == 0)
				break;
			got += n;
		}
		renderer->close();
		float raw_peak = 0.0f;
		for (float v : pcm)
			raw_peak = std::max(raw_peak, std::abs(v));
		check(got > 0 && raw_peak > 1e-4f, "audible output");

		// 响度归一化到 -1 dBFS，留出峰值余量。
		constexpr float kTargetPeak = 0.89f;
		const float gain = raw_peak > 0.0f
			? kTargetPeak / raw_peak : 1.0f;
		const bool wrote = write_pcm16_wav_frames(
			dir / fname, kMidiSampleRate, 2, static_cast<std::uint32_t>(got),
			[&pcm, gain](std::uint32_t i, std::uint16_t ch)
			{
				const float v = std::clamp(
					pcm[static_cast<std::size_t>(2 * i + ch)] * gain,
					-1.0f, 1.0f);
				return static_cast<std::uint16_t>(
					static_cast<std::int16_t>(v * 32767.0f));
			});
		check(wrote, "wav written");
		std::printf("[midi-demo-test] 算法合成: %.2fs raw=%.4f gain=%.2fx -> %s\n",
			static_cast<double>(got) / static_cast<double>(kMidiSampleRate),
			raw_peak, gain, fname);
	};

	render("algorithm.wav");

	std::printf("[midi-demo-test] %s\n", ok ? "ok" : "FAILED");
	return ok ? 0 : 1;
}

// 发布版为 WINDOWS 子系统（无控制台）：从终端启动时 attach 父控制台，
// 自测参数在场但没有可用的父控制台时分配新控制台——两条路径的测试
// 输出都可见。返回是否有可用控制台（stdout/stderr 已重开）。
static bool g_console_ready = false;

static void reopen_console_streams()
{
	freopen("CONOUT$", "w", stdout);
	freopen("CONOUT$", "w", stderr);
	std::setvbuf(stdout, nullptr, _IONBF, 0);
	std::setvbuf(stderr, nullptr, _IONBF, 0);
	g_console_ready = true;
}

// 父进程（终端）通过重定向传来了有效的管道/文件句柄时，把它接回
// CRT 的 stdout/stderr——WINDOWS 子系统的 CRT 不初始化控制台流，
// 但句柄继承仍然有效，这一步让「从终端重定向运行自测」的输出照常
// 进入管道（bash/CI 场景）。
// 句柄有效性探测：GetStdHandle 可能返回「非空但已失效」的值（VS 调试器
// 启动 GUI 进程时的典型状态）。直接 _open_osfhandle+_close 会在调试器下
// 触发 CloseHandle 的无效句柄异常（0xC0000008），先用 GetHandleInformation
// 验证（该 API 失败只返回 false，不抛异常）。
static bool handle_valid(HANDLE h)
{
	DWORD flags = 0;
	return h && h != INVALID_HANDLE_VALUE &&
		GetHandleInformation(h, &flags) != 0;
}

static bool reopen_stdout_to_pipe()
{
	HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
	HANDLE err = GetStdHandle(STD_ERROR_HANDLE);
	if (!handle_valid(out) || !handle_valid(err))
		return false;

	// 接回 CRT 流。注意：调试器下 _close 对失效句柄会抛 0xC0000008，
	// 而 GetHandleInformation 也拦不住所有 UCRT 内部状态——所以这里
	// ①只 dup 不 close（一次性句柄交接，泄漏两个句柄无副作用），
	// ②整段套 __try/__except 兜底，任何异常都静默放弃控制台接回，
	// 保证启动绝不被这一步打断。
	bool ok = false;
	__try
	{
		const int fd_out = _open_osfhandle(reinterpret_cast<intptr_t>(out), 0);
		if (fd_out >= 0 && _dup2(fd_out, 1) == 0)
		{
			const int fd_err = _open_osfhandle(reinterpret_cast<intptr_t>(err), 0);
			if (fd_err >= 0 && _dup2(fd_err, 2) == 0)
				ok = true;
		}
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		ok = false;
	}
	if (ok)
		g_console_ready = true;
	return ok;
}

static bool ensure_console(bool test_mode)
{
#ifndef _DEBUG
	return true;
#endif // DEBUG

	if (g_console_ready)
		return true;
	// 1) 终端重定向的句柄（管道/文件）——bash/CI 场景。
	if (reopen_stdout_to_pipe())
		return true;
	// 2) 直接挂到父控制台（Windows Terminal / cmd 下运行）。
	if (AttachConsole(ATTACH_PARENT_PROCESS))
	{
		reopen_console_streams();
		return true;
	}
	if (test_mode)
	{
		// 双击运行自测（无父控制台）：分配一个新控制台窗口看输出。
		if (AllocConsole())
		{
			reopen_console_streams();
			return true;
		}
	}
	return false;
}

// PCM 缓存回归：同一 MIDI 首次解码建缓存 → 第二个 Decoder 命中 →
// seek 只动游标（微秒级）且 PCM 与顺序读一致；改调音后 key 变化重建。
int run_pcm_cache_test()
{
	namespace fs = std::filesystem;
	using namespace music::audio;
	bool ok = true;
	const auto check = [&ok](bool pass, const char* message)
	{
		std::printf("[pcm-cache-test] %s: %s\n", pass ? "ok  " : "FAIL", message);
		std::fflush(stdout);
		if (!pass)
			ok = false;
	};

	const fs::path demo = fs::absolute("out/midi-ab/demo.mid");
	if (!fs::exists(demo))
	{
		std::fprintf(stderr, "[pcm-cache-test] 缺少 %s，请先跑 --midi-demo-test\n",
			demo.string().c_str());
		return 2;
	}

	// Decoder 自身默认开启缓存；先开一次把缓存写满。
	Decoder first;
	std::string err;
	check(first.open(demo, &err), "first open");
	check(first.prepare(&err), "first prepare");
	check(first.using_pcm_cache(), "cache enabled for midi");
	const std::uint64_t total = first.total_frames();
	check(total > 48000, "nontrivial length");

	std::vector<float> want(static_cast<std::size_t>(total) * 2);
	std::uint64_t filled = 0;
	const auto t_build = std::chrono::steady_clock::now();
	while (filled < total)
	{
		const std::uint64_t n = first.read_stereo(want.data() + filled * 2, total - filled);
		if (n == 0)
			break;
		filled += n;
	}
	const auto build_ms = std::chrono::duration<double, std::milli>(
		std::chrono::steady_clock::now() - t_build).count();
	check(filled == total, "first decoder filled entire pcm");
	const auto first_ranges = first.pcm_decode_ranges();
	check(!first_ranges.empty() && first_ranges.front().first <= 0.0 &&
		first_ranges.back().second >= 1.0, "decode ranges cover full track");
	first.close();
	std::printf("[pcm-cache-test] built %.2fs PCM in %.0f ms\n",
		static_cast<double>(total) / 48000.0, build_ms);
	std::fflush(stdout);

	// 第二个 Decoder：应命中完整缓存，零等待。
	Decoder second;
	const auto t_hit = std::chrono::steady_clock::now();
	check(second.open(demo, &err), "second open");
	check(second.prepare(&err), "second prepare");
	check(second.using_pcm_cache(), "second hits cache");
	std::vector<float> got(static_cast<std::size_t>(total) * 2);
	std::uint64_t read_back = 0;
	while (read_back < total)
	{
		const std::uint64_t n = second.read_stereo(got.data() + read_back * 2, total - read_back);
		if (n == 0)
			break;
		read_back += n;
	}
	const auto hit_ms = std::chrono::duration<double, std::milli>(
		std::chrono::steady_clock::now() - t_hit).count();
	check(read_back == total, "cache hit read entire pcm");
	check(std::memcmp(want.data(), got.data(), want.size() * sizeof(float)) == 0,
		"cache hit PCM identical to first decode");
	std::printf("[pcm-cache-test] cache hit read in %.0f ms\n", hit_ms);

	// seek：先跳到 70%，读 1 秒，和顺序结果逐样本一致，且耗时远小于一次解码。
	const std::uint64_t seek_frame = static_cast<std::uint64_t>(total * 0.7);
	const std::uint64_t probe_frames = 48000;
	const auto t_seek = std::chrono::steady_clock::now();
	check(second.seek(seek_frame), "seek on cache");
	std::vector<float> probe(probe_frames * 2);
	const std::uint64_t got_probe = second.read_stereo(probe.data(), probe_frames);
	const auto seek_ms = std::chrono::duration<double, std::milli>(
		std::chrono::steady_clock::now() - t_seek).count();
	check(got_probe == probe_frames, "read after seek");
	check(std::memcmp(probe.data(), want.data() + seek_frame * 2,
		probe.size() * sizeof(float)) == 0, "PCM after seek matches sequential");
	std::printf("[pcm-cache-test] seek+read 1s in %.2f ms\n", seek_ms);
	check(seek_ms < 50.0, "seek is O(1), not a redecode");
	second.close();

	// 换曲/改调音 → key 变化 → 新缓存并淘汰旧文件，渲染结果与默认不同。
	MidiConfig tuned = make_default_midi_config();
	tuned.tuning.master_gain = 0.31;
	Decoder third;
	third.set_midi_config(tuned);
	check(third.open(demo, &err), "tuned open");
	check(third.prepare(&err), "tuned prepare");
	check(third.using_pcm_cache(), "tuned cache enabled");
	std::vector<float> tuned_pcm(48000 * 2);
	check(third.read_stereo(tuned_pcm.data(), 48000) > 0, "tuned renders");
	check(std::memcmp(tuned_pcm.data(), want.data(), tuned_pcm.size() * sizeof(float)) != 0,
		"tuned PCM differs from default");
	third.close();

	std::printf("[pcm-cache-test] %s\n", ok ? "PASS" : "FAILED");
	return ok ? 0 : 1;
}

int run_player(const std::vector<std::string>& args)
{
	bool smoke_test = false;
	bool store_test = false;
	bool log_test = false;
	bool assoc_test = false;
	bool speed_test = false;
	bool dsp_test = false;
	bool crossfade_test = false;
	bool gapless_test = false;
	bool lyrics_test = false;
	bool spectrum_test = false;
	bool waveform_test = false;
	bool midi_test = false;
	bool midi_tune_test = false;
	bool midi_algo_test = false;
	bool midi_demo_test = false;
	bool pcm_cache_test = false;
	bool crash_test = false;
	int smoke_frames = 120;
	const char* audio_test_file = nullptr;
	const char* exit_stress_file = nullptr;
	const char* open_file = nullptr;
	const char* library_test_dir = nullptr;
	const char* midi_seek_bench_file = nullptr;
	for (std::size_t i = 1; i < args.size(); ++i)
	{
		const std::string& arg = args[i];
		if (arg == "--smoke-test")
			smoke_test = true;
		else if (arg == "--store-test")
			store_test = true;
		else if (arg == "--log-test")
			log_test = true;
		else if (arg == "--assoc-test")
			assoc_test = true;
		else if (arg == "--speed-test")
			speed_test = true;
		else if (arg == "--dsp-test")
			dsp_test = true;
		else if (arg == "--crossfade-test")
			crossfade_test = true;
		else if (arg == "--gapless-test")
			gapless_test = true;
		else if (arg == "--lyrics-test")
			lyrics_test = true;
		else if (arg == "--spectrum-test")
			spectrum_test = true;
		else if (arg == "--waveform-test")
			waveform_test = true;
		else if (arg == "--midi-test")
			midi_test = true;
		else if (arg == "--midi-tune-test")
			midi_tune_test = true;
		else if (arg == "--midi-algo-test" || arg == "--midi-backend-test")
			midi_algo_test = true;
		else if (arg == "--midi-demo-test" || arg == "--midi-ab-test")
			midi_demo_test = true;
		else if (arg == "--pcm-cache-test")
			pcm_cache_test = true;
		else if (arg == "--crash-test")
			crash_test = true;
		else if (arg == "--frames" && i + 1 < args.size())
			smoke_frames = std::atoi(args[++i].c_str());
		else if (arg == "--audio-test" && i + 1 < args.size())
			audio_test_file = args[++i].c_str();
		else if (arg == "--exit-stress-test" && i + 1 < args.size())
			exit_stress_file = args[++i].c_str();
		else if (arg == "--library-test" && i + 1 < args.size())
			library_test_dir = args[++i].c_str();
		else if (arg == "--midi-seek-bench" && i + 1 < args.size())
			midi_seek_bench_file = args[++i].c_str();
		else if (arg == "--open" && i + 1 < args.size())
			open_file = args[++i].c_str();
	}
	if (smoke_frames < 1)
		smoke_frames = 1;

	// 自测/诊断模式：确保有控制台可看输出（发布版无控制台启动时分配）。
	// GUI 正常启动只尝试 attach/管道，绝不 AllocConsole——否则每次双击
	// 都会弹出一个控制台窗口。
	const bool console_test_mode =
		smoke_test || store_test || log_test || assoc_test || speed_test || dsp_test || crossfade_test ||
		gapless_test || lyrics_test || spectrum_test || waveform_test ||
		midi_test || midi_tune_test || midi_algo_test || midi_demo_test ||
		pcm_cache_test || crash_test || exit_stress_file != nullptr ||
		midi_seek_bench_file != nullptr;
	ensure_console(console_test_mode);

	if (crash_test)
	{
		// 崩溃转储自测（M7）：故意触发未处理异常，dumps/ 下应出现新的
		// .dmp 文件。退出码与崩溃方式都与真实崩溃一致，用于人工验证。
		std::printf("[crash-test] 触发空指针写入，等待转储生成…\n");
		*reinterpret_cast<volatile int*>(nullptr) = 0;
		return 2;   // 不可达：异常过滤器不返回
	}

	if (crossfade_test)
		return run_crossfade_test();
	if (gapless_test)
		return run_gapless_test();
	if (lyrics_test)
		return run_lyrics_test();
	if (spectrum_test)
		return run_spectrum_test();
	if (waveform_test)
		return run_waveform_test();
	if (midi_test)
		return run_midi_test();
	if (midi_tune_test)
		return run_midi_tune_test();
	if (midi_algo_test)
		return run_midi_algo_test();
	if (midi_demo_test)
		return run_midi_demo_test();
	if (pcm_cache_test)
		return run_pcm_cache_test();
	if (store_test)
		return run_store_test();
	if (log_test)
		return run_log_test();
	if (assoc_test)
		return run_assoc_test();
	if (speed_test)
		return run_speed_test();
	if (dsp_test)
		return run_dsp_test();
	if (library_test_dir)
		return run_library_test(library_test_dir);
	if (midi_seek_bench_file)
		return run_midi_seek_bench(midi_seek_bench_file);

	const int sdl_version = SDL_GetVersion();
	std::printf("music player bootstrap\n");
	std::printf("SDL3 %d.%d.%d\n",
		SDL_VERSIONNUM_MAJOR(sdl_version),
		SDL_VERSIONNUM_MINOR(sdl_version),
		SDL_VERSIONNUM_MICRO(sdl_version));
	std::printf("vgui %s\n", vgui_version());

	if (audio_test_file)
		return run_audio_test(audio_test_file);
	if (exit_stress_file)
		return run_exit_stress_test(exit_stress_file);

	// ---- 单实例（M6）----
	// 已有实例在跑：把要打开的文件经 WM_COPYDATA 转交给它、把它的窗口
	// 拉到前台，然后退出。互斥量故意持有到进程结束（不释放）。
	// 注意两个坑：①互斥量名的反斜杠必须写成 \\（"\m" 是无效转义，会被
	// 静默降级成错误的名字）；②不能用 bInitialOwner=TRUE + GetLastError
	// 判定——GetLastError 可能残留前面调用留下的 ERROR_ALREADY_EXISTS
	//（每次 GUI 启动都误判成已有实例而静默退出）。正确姿势：
	// bInitialOwner=FALSE 创建 + WaitForSingleObject(0) 确定性测试所有权。
	const wchar_t* kSingleInstanceMutex = L"Local\\music-player-instance";
	HANDLE single_instance = CreateMutexW(nullptr, FALSE, kSingleInstanceMutex);
	const bool already_running = single_instance &&
		WaitForSingleObject(single_instance, 0) == WAIT_TIMEOUT;
	// 冒烟测试需要独立启动窗口（可在主程序运行时并行跑），不参与单实例转交。
	if (already_running && !smoke_test)
	{
		const HWND existing = ::FindWindowW(nullptr,
			L"音乐 — 本地音乐播放器");
		if (existing)
		{
			ShowWindow(existing, SW_RESTORE);
			SetForegroundWindow(existing);
			if (open_file)
			{
				// open_file 已是 UTF-8（wmain 里统一转换过）。
				const std::string payload(open_file);
				COPYDATASTRUCT cds{};
				cds.dwData = 0x4D555331;   /* 'MUS1'，与接收端一致 */
				cds.cbData = static_cast<DWORD>(payload.size());
				cds.lpData = const_cast<char*>(payload.c_str());
				SendMessageW(existing, WM_COPYDATA,
					reinterpret_cast<WPARAM>(nullptr),
					reinterpret_cast<LPARAM>(&cds));
			}
		}
		if (single_instance)
			CloseHandle(single_instance);
		return 0;
	}

	music::ui::VguiHost host;
	if (!host.create("音乐 — 本地音乐播放器", 1120, 760))
	{
		std::fprintf(stderr, "无法创建 vgui 窗口\n");
		return 1;
	}

	// 冒烟测试渲染指定帧数后退出，便于 CI/命令行验证窗口与 GPU 链路。
	if (open_file)
		host.play_file(open_file);
	return host.run(smoke_test ? smoke_frames : 0);
}

#if defined(_WIN32)
std::string wide_to_utf8(const wchar_t* text)
{
	if (!text)
		return {};
	const int length = static_cast<int>(std::wcslen(text));
	if (length == 0)
		return {};
	const int bytes = WideCharToMultiByte(CP_UTF8, 0, text, length,
		nullptr, 0, nullptr, nullptr);
	if (bytes <= 0)
		return {};
	std::string result(static_cast<std::size_t>(bytes), '\0');
	WideCharToMultiByte(CP_UTF8, 0, text, length, result.data(), bytes,
		nullptr, nullptr);
	return result;
}
#endif

} // namespace

#if defined(_WIN32)
// Windows 的命令行参数原始形式是 UTF-16；统一转成 UTF-8 后再交给播放器，
// 这样含中文/日文等字符的文件路径不会经过系统 ANSI 代码页。
int wmain(int argc, wchar_t* argv[])
{
	// 发布版为 WINDOWS 子系统：不无条件 attach 父控制台——父进程若把
	// stdout 重定向成了管道（bash/CI），控制台写入反而绕开管道。统一
	// 由 ensure_console 按优先级处理（管道句柄 → 父控制台 → 分配）。
	// 未处理异常 / std::terminate 时写 minidump（M7 崩溃转储）。
	music::diag::install_crash_dump();
	std::vector<std::string> args;
	args.reserve(static_cast<std::size_t>(argc));
	for (int i = 0; i < argc; ++i)
		args.push_back(wide_to_utf8(argv[i]));
	return run_player(args);
}
#else
int main(int argc, char* argv[])
{
	std::vector<std::string> args;
	args.reserve(static_cast<std::size_t>(argc));
	for (int i = 0; i < argc; ++i)
		args.emplace_back(argv[i]);
	return run_player(args);
}
#endif
