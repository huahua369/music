// music.cpp: 定义应用程序的入口点。
//

#include "audio/AudioEngine.h"
#include "library/CoverArt.h"
#include "library/LibraryService.h"
#include "ui/VguiHost.h"

#include <SDL3/SDL.h>
#include <vgui/vgui.h>

#if defined(_WIN32)
#include <windows.h>
#endif

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <fstream>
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
	engine.seek(target);
	std::this_thread::sleep_for(600ms);
	snap = engine.snapshot();
	std::printf("[audio-test] seek %.0f ms -> 当前位置 %.0f ms\n",
		target, snap.position_ms);
	if (snap.position_ms < target - 50.0)
	{
		std::fprintf(stderr, "[audio-test] seek 未生效\n");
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

	// ---- 第三次：目录全部不可达时，绝不能把曲库清空并写进 JSON ----
	// 用独立实例 + 独立文件，避免把主测试 JSON 覆写成异常状态。
	const std::filesystem::path storage3 =
		std::filesystem::absolute("out/library-test-unavailable.json");
	mlib::LibraryService lib3;
	lib3.set_storage_path(storage);
	lib3.load();
	lib3.set_storage_path(storage3);
	if (!lib3.folders().empty())
	{
		const std::string only_root = lib3.folders().front();
		lib3.remove_folder(only_root);
	}
	lib3.scan_blocking();
	const auto s3 = lib3.last_scan_stats();
	int missing = 0;
	for (const auto& t : lib3.tracks())
		if (t.missing) ++missing;
	std::printf("[library-test] #3 roots-unavailable: tracks=%zu removed=%zu "
		"missing=%d\n", lib3.tracks().size(), s3.removed, missing);
	const bool kept = lib3.tracks().size() == count1 && s3.removed == 0;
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

	// UTF-8 路径统计（不依赖控制台代码页，只看非 ASCII 字节）。
	int utf8_paths = 0;
	for (const auto& t : lib.tracks())
	{
		for (unsigned char c : t.path)
		{
			if (c >= 0x80) { ++utf8_paths; break; }
		}
	}
	std::printf("[library-test] utf8_paths=%d  recently_added=%zu\n",
		utf8_paths, lib.recently_added(3).size());

	// 每首曲目都必须有可用时长与音频参数（TagLib 优先，Decoder 兜底）。
	const bool metadata_ok = with_duration == count1 && with_audio == count1;
	const bool ok = json_size > 0 && loaded && count2 == count1 &&
		s2.added == 0 && lib2.tracks().size() == count1 && kept &&
		metadata_ok && cover_ok && sidecar_ok;
	std::printf("[library-test] %s\n", ok ? "ok" : "FAILED");
	return ok ? 0 : 1;
}

int run_player(const std::vector<std::string>& args)
{
	bool smoke_test = false;
	int smoke_frames = 120;
	const char* audio_test_file = nullptr;
	const char* open_file = nullptr;
	const char* library_test_dir = nullptr;
	for (std::size_t i = 1; i < args.size(); ++i)
	{
		const std::string& arg = args[i];
		if (arg == "--smoke-test")
			smoke_test = true;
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

	music::ui::VguiHost host;
	if (!host.create("music — 本地音乐播放器", 1120, 760))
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
