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
#include "audio/Dsp.h"
#include "audio/Spectrum.h"
#include "library/CoverArt.h"
#include "library/LibraryService.h"
#include "library/Lyrics.h"
#include "playback/PlayQueue.h"
#include "playback/PlaybackStore.h"
#include "playback/PlaylistIO.h"
#include "ui/VguiHost.h"
#include "ui/CrashDump.h"

#include <SDL3/SDL.h>
#include <taglib/id3v2tag.h>
#include <taglib/unsynchronizedlyricsframe.h>
#include <taglib/wavfile.h>
#include <vgui/vgui.h>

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
	if (snap.position_ms < target - 50.0)
	{
		std::fprintf(stderr, "[audio-test] seek 未生效\n");
		return 1;
	}

	// 结尾判定：seek 到中段后必须能自然播完并进入 Ended。
	// 设备缓冲里还压着尾部音频时不能提前判结束（会截歌），
	// 但也不能永远停在 Playing（否则自动切歌 / 单曲循环都不会触发）。
	snap = wait_state(music::audio::PlayerState::Ended, 8000);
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

// 写一个 16-bit PCM 单声道正弦波 WAV（交叉淡化自测的素材）。
bool write_pcm16_wav(const std::filesystem::path& path, double hz,
	double seconds, int rate)
{
	std::ofstream f(path, std::ios::binary);
	if (!f)
		return false;
	const auto put32 = [&f](std::uint32_t v)
	{ f.write(reinterpret_cast<const char*>(&v), 4); };
	const auto put16 = [&f](std::uint16_t v)
	{ f.write(reinterpret_cast<const char*>(&v), 2); };
	const std::uint32_t frames =
		static_cast<std::uint32_t>(seconds * static_cast<double>(rate));
	const std::uint32_t data_bytes = frames * 2;
	f.write("RIFF", 4);
	put32(36 + data_bytes);
	f.write("WAVE", 4);
	f.write("fmt ", 4);
	put32(16);
	put16(1);          // PCM
	put16(1);          // 单声道
	put32(static_cast<std::uint32_t>(rate));
	put32(static_cast<std::uint32_t>(rate) * 2);
	put16(2);
	put16(16);
	f.write("data", 4);
	put32(data_bytes);
	for (std::uint32_t i = 0; i < frames; ++i)
	{
		const double t = static_cast<double>(i) / static_cast<double>(rate);
		const double v = 0.6 * std::sin(6.283185307179586 * hz * t);
		const std::int16_t s = static_cast<std::int16_t>(v * 32767.0);
		f.write(reinterpret_cast<const char*>(&s), 2);
	}
	return f.good();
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

	// ---- 重新定位：换路径但记录不丢，非法目标全部拒绝 ----
	// 用独立实例 + 独立 JSON：临时目录的曲目不能混进主测试的曲库统计里。
	bool relocate_ok = false;
	{
		const auto from_dir = std::filesystem::absolute("out/library-relocate-a");
		const auto to_dir = std::filesystem::absolute("out/library-relocate-b");
		const auto rel_json = std::filesystem::absolute("out/library-relocate.json");
		std::filesystem::remove_all(from_dir, ec);
		std::filesystem::remove_all(to_dir, ec);
		std::filesystem::remove(rel_json, ec);
		std::filesystem::create_directories(from_dir, ec);
		std::filesystem::create_directories(to_dir, ec);

		// 借曲库里的真实文件当样本：relocate 会重新读标签，空壳文件读不出元数据。
		std::vector<std::filesystem::path> seeds;
		for (const auto& t : lib.tracks())
		{
			if (!t.missing && !t.path.empty())
				seeds.push_back(mlib::path_from_utf8(t.path));
			if (seeds.size() >= 2)
				break;
		}

		bool moved_ok = false;
		bool reject_missing = false;
		bool reject_ext = false;
		bool reject_taken = false;
		if (seeds.size() >= 2)
		{
			const auto a1 = from_dir / mlib::path_from_utf8(
				"原位置一" + mlib::path_to_utf8(seeds[0].extension()));
			const auto a2 = from_dir / mlib::path_from_utf8(
				"原位置二" + mlib::path_to_utf8(seeds[1].extension()));
			std::filesystem::copy_file(seeds[0], a1,
				std::filesystem::copy_options::overwrite_existing, ec);
			std::filesystem::copy_file(seeds[1], a2,
				std::filesystem::copy_options::overwrite_existing, ec);

			mlib::LibraryService rl;
			rl.set_storage_path(rel_json);
			rl.add_folder(mlib::path_to_utf8(from_dir));
			rl.scan_blocking();
			const std::string old1 = mlib::path_to_utf8(a1);
			const std::string old2 = mlib::path_to_utf8(a2);
			const mlib::Track* before = rl.find_by_path(old1);
			const std::uint64_t added_before = before ? before->added_at : 0;
			const double duration_before = before ? before->duration_ms : 0.0;
			const std::size_t n_before = rl.tracks().size();

			// 模拟用户把文件挪到另一个文件夹，再指给播放器。
			const auto moved = to_dir / mlib::path_from_utf8(
				"新位置一" + mlib::path_to_utf8(a1.extension()));
			std::filesystem::rename(a1, moved, ec);
			const std::string moved_u8 = mlib::path_to_utf8(moved);

			std::string rel_err;
			const bool relocated = rl.relocate(old1, moved_u8, &rel_err);
			const mlib::Track* after = rl.find_by_path(moved_u8);
			moved_ok = relocated && after && !after->missing &&
				after->added_at == added_before &&
				std::abs(after->duration_ms - duration_before) < 1.0 &&
				rl.tracks().size() == n_before && !rl.find_by_path(old1);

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

		relocate_ok = moved_ok && reject_missing && reject_ext && reject_taken;
		std::printf("[library-test] relocate: moved=%s reject(missing/ext/taken)=%d/%d/%d\n",
			moved_ok ? "yes" : "no", reject_missing ? 1 : 0, reject_ext ? 1 : 0,
			reject_taken ? 1 : 0);

		// 临时媒体必须清掉，否则后续 --library-test out 会把它当曲库内容扫进去。
		std::filesystem::remove_all(from_dir, ec);
		std::filesystem::remove_all(to_dir, ec);
		std::filesystem::remove(rel_json, ec);
		std::filesystem::remove(std::filesystem::path(
			mlib::path_to_utf8(rel_json) + ".bak"), ec);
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
		std::filesystem::remove_all(async_dir, ec);
		std::filesystem::remove(async_json, ec);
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
		al.scan_async();
		al.scan_async();   // 第二次：进行中被补扫接住，或走 join 后新起
		const bool dirty1 = wait_dirty();
		// 等线程函数退出——此刻 joinable 仍为 true，正是会 terminate 的窗口。
		while (al.scan_in_progress())
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		al.scan_async();   // 修复前：这里 std::terminate
		const bool dirty2 = wait_dirty();
		const std::size_t expect_async = seeds_cache.empty() ? 0 : 1;
		// 末轮报告可能是增量扫描（added=0），但曲目不能丢、也不能误删。
		async_ok = dirty1 && dirty2 && al.tracks().size() == expect_async &&
			al.last_scan_report().stats.removed == 0;
		std::printf("[library-test] async-rescan: dirty=%d/%d tracks=%zu "
			"report_added=%zu\n",
			dirty1 ? 1 : 0, dirty2 ? 1 : 0, al.tracks().size(),
			al.last_scan_report().stats.added);
		std::filesystem::remove_all(async_dir, ec);
		std::filesystem::remove(async_json, ec);
		std::filesystem::remove(std::filesystem::path(
			mlib::path_to_utf8(async_json) + ".bak"), ec);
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
	const bool report_ok = report1.stats.added == s1.added &&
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

	const bool ok = json_size > 0 && loaded && count2 == count1 &&
		s2.added == 0 && lib2.tracks().size() == count1 && kept &&
		metadata_ok && cover_ok && sidecar_ok && relocate_ok &&
		async_ok && nested_ok && depth_ok && remove_ok && report_ok;
	std::printf("[library-test] %s\n", ok ? "ok" : "FAILED");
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

	// ---- 未来版本拒绝读取 ----
	{
		std::ofstream f(future_storage, std::ios::binary | std::ios::trunc);
		f << "{\"schema_version\": 999}";
	}
	mp::PlaybackStore future;
	future.set_storage_path(future_storage);
	check(!future.load(), "reject newer schema_version");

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
			"word-level tags are stripped");
		check(parsed.lines[3].text.empty(), "instrumental blank line preserved");
		check(parsed.lines[4].time_ms == 30500.0, "second timestamp of one line");
	}
	check(parsed.line_at(0.0) == ml::Lyrics::npos, "before first line is npos");
	check(parsed.line_at(500.0) == 0 && parsed.line_at(2499.0) == 0,
		"line_at holds until next timestamp");
	check(parsed.line_at(2500.0) == 1, "line_at advances on exact timestamp");
	check(parsed.line_at(999999.0) == 4, "line_at clamps to last line");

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
		check(write_tagged_wav(audio, "[offset:+100]\n[00:03.50]内嵌第一行\r\n"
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

		const fs::path plain = media / fs::path(u8"纯文本曲目.wav");
		check(write_tagged_wav(plain, "开头\r\n\r\n第二段\r收尾\n", "verse"),
			"write described USLT fixture");
		const auto words = ml::load_lyrics(ml::path_to_utf8(plain));
		check(words.embedded && !words.empty() && words.lines.empty() &&
			words.plain_lines == std::vector<std::string>{ "开头", "", "第二段", "收尾" } &&
			words.line_at(60'000.0) == ml::Lyrics::npos,
			"described USLT preserves verse breaks without a timeline");

		const fs::path mixed = media / "mixed.wav";
		check(write_tagged_wav(mixed, "[00:00.00]有时间的行\n没有时间的行", ""),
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

int run_player(const std::vector<std::string>& args)
{
	bool smoke_test = false;
	bool store_test = false;
	bool dsp_test = false;
	bool crossfade_test = false;
	bool gapless_test = false;
	bool lyrics_test = false;
	bool spectrum_test = false;
	bool crash_test = false;
	int smoke_frames = 120;
	const char* audio_test_file = nullptr;
	const char* open_file = nullptr;
	const char* library_test_dir = nullptr;
	for (std::size_t i = 1; i < args.size(); ++i)
	{
		const std::string& arg = args[i];
		if (arg == "--smoke-test")
			smoke_test = true;
		else if (arg == "--store-test")
			store_test = true;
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
		else if (arg == "--crash-test")
			crash_test = true;
		else if (arg == "--frames" && i + 1 < args.size())
			smoke_frames = std::atoi(args[++i].c_str());
		else if (arg == "--audio-test" && i + 1 < args.size())
			audio_test_file = args[++i].c_str();
		else if (arg == "--library-test" && i + 1 < args.size())
			library_test_dir = args[++i].c_str();
		else if (arg == "--open" && i + 1 < args.size())
			open_file = args[++i].c_str();
	}
	if (smoke_frames < 1)
		smoke_frames = 1;

	// 自测/诊断模式：确保有控制台可看输出（发布版无控制台启动时分配）。
	// GUI 正常启动只尝试 attach/管道，绝不 AllocConsole——否则每次双击
	// 都会弹出一个控制台窗口。
	const bool console_test_mode =
		smoke_test || store_test || dsp_test || crossfade_test ||
		gapless_test || lyrics_test || spectrum_test || crash_test;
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
	if (store_test)
		return run_store_test();
	if (dsp_test)
		return run_dsp_test();
	if (library_test_dir)
		return run_library_test(library_test_dir);

	const int sdl_version = SDL_GetVersion();
	std::printf("music player bootstrap\n");
	std::printf("SDL3 %d.%d.%d\n",
		SDL_VERSIONNUM_MAJOR(sdl_version),
		SDL_VERSIONNUM_MINOR(sdl_version),
		SDL_VERSIONNUM_MICRO(sdl_version));
	std::printf("vgui %s\n", vgui_version());

	if (audio_test_file)
		return run_audio_test(audio_test_file);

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
	if (already_running)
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
