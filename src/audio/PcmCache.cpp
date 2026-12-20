// PcmCache.cpp: 整曲 PCM 缓存。后台线程把源解码为交错 float32 立体声，
// 写入 hz::mfile_t 内存映射的临时文件；播放线程只读映射，seek 变成游标赋值。
#include "audio/PcmCache.h"

#include "audio/Decoder.h"
#include "audio/MidiBackend.h"

#include "mapView.h"   // hz::mfile_t（vgui::vgui 已随主程序链接）

#include <SDL3/SDL.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <iostream>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <mutex>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

namespace fs = std::filesystem;

namespace music::audio {
namespace {

// 缓存文件头（固定 64 字节，小端）。written 只在整曲写满时置 total_frames，
// 供下次启动认定缓存完整；播放线程按「已解码区间」读取，数据从
// kHeaderBytes 起交错立体声 float32。
struct CacheHeader {
	char magic[8] = { 'M','U','P','C','M','0','0','1' };
	std::uint32_t version = 1;
	std::uint32_t sample_rate = 0;
	std::uint64_t total_frames = 0;
	std::uint64_t written = 0;       // 8 字节对齐，原子访问
	std::uint64_t key_hash = 0;      // 路径+大小+mtime+调音 的 FNV-1a
	std::uint64_t reserved[3] = {};
};
static_assert(sizeof(CacheHeader) == 64, "cache header must be 64 bytes");
constexpr std::size_t kHeaderBytes = sizeof(CacheHeader);
constexpr std::uint64_t kChunkFrames = 4096;
constexpr int kCacheVersion = 1;

std::uint64_t fnv1a(const void* data, std::size_t len, std::uint64_t seed = 14695981039346656037ULL)
{
	const auto* p = static_cast<const unsigned char*>(data);
	std::uint64_t h = seed;
	for (std::size_t i = 0; i < len; ++i)
	{
		h ^= p[i];
		h *= 1099511628211ULL;
	}
	return h;
}

void hash_bytes(std::uint64_t& h, const void* data, std::size_t len)
{
	h = fnv1a(data, len, h);
}

// MIDI 的渲染取决于调音参数；把影响声音的字段纳入 key，UI 当前族等无关
// 状态不算。逐字段哈希避免结构体 padding 的不确定性。
std::uint64_t tuning_hash(const MidiTuningSettings& t)
{
	std::uint64_t h = 14695981039346656037ULL;
	hash_bytes(h, &t.a4_hz, sizeof(t.a4_hz));
	const int scale = static_cast<int>(t.scale);
	hash_bytes(h, &scale, sizeof(scale));
	hash_bytes(h, &t.master_gain, sizeof(t.master_gain));
	for (const auto& v : t.voices)
	{
		hash_bytes(h, &v.harmonics, sizeof(v.harmonics));
		hash_bytes(h, &v.brightness, sizeof(v.brightness));
		hash_bytes(h, &v.detune_cents, sizeof(v.detune_cents));
		hash_bytes(h, &v.vibrato_depth, sizeof(v.vibrato_depth));
		hash_bytes(h, &v.vibrato_rate, sizeof(v.vibrato_rate));
		hash_bytes(h, &v.attack_ms, sizeof(v.attack_ms));
		hash_bytes(h, &v.decay_ms, sizeof(v.decay_ms));
		hash_bytes(h, &v.sustain, sizeof(v.sustain));
		hash_bytes(h, &v.release_ms, sizeof(v.release_ms));
		hash_bytes(h, &v.pan, sizeof(v.pan));
		hash_bytes(h, &v.level, sizeof(v.level));
	}
	return h;
}

std::uint64_t source_key(const fs::path& source, std::uint64_t size,
	std::uint64_t mtime, bool midi, const MidiConfig* config)
{
	const auto u8 = source.u8string();
	const std::string text(reinterpret_cast<const char*>(u8.data()), u8.size());
	std::uint64_t h = fnv1a(text.data(), text.size());
	hash_bytes(h, &size, sizeof(size));
	hash_bytes(h, &mtime, sizeof(mtime));
	const int kind = midi ? 1 : 0;
	hash_bytes(h, &kind, sizeof(kind));
	if (midi && config)
	{
		const auto th = tuning_hash(config->tuning);
		hash_bytes(h, &th, sizeof(th));
	}
	return h;
}

std::uint64_t file_mtime(const fs::path& p)
{
	std::error_code ec;
	const auto ft = fs::last_write_time(p, ec);
	if (ec)
		return 0;
	return static_cast<std::uint64_t>(ft.time_since_epoch().count());
}

std::uint64_t file_size(const fs::path& p)
{
	std::error_code ec;
	return static_cast<std::uint64_t>(fs::file_size(p, ec));
}

fs::path from_utf8(std::string_view s)
{
	// 与 PlaybackStore/LibraryService 一致：按 UTF-8 字节构造路径。
	// 不能把 UTF-8 字节硬塞进 wstring，否则中文用户目录会被拆成乱码。
	return fs::path(std::u8string(
		reinterpret_cast<const char8_t*>(s.data()), s.size()));
}

// 与 PlaybackStore::default_storage_path 同策略，但不依赖 playback 层。
fs::path storage_dir()
{
	if (const char* base = SDL_GetBasePath())
	{
		// SDL_GetBasePath() 返回的是 SDL 内部缓存的 const 指针，由 SDL 在
		// SDL_Quit() 里统一释放；这里 SDL_free 会造成双重释放，退出时
		// CRT 在 SDL_QuitFilesystem() 里检测到堆损坏并断点。
		// 对比 SDL_GetPrefPath()：那个才返回需要调用方 SDL_free 的堆字符串。
		const fs::path exe_dir = from_utf8(std::string_view(base));
		std::error_code ec;
		if (fs::exists(exe_dir / "portable.flag", ec))
			return exe_dir / "data";
	}
	if (char* pref = SDL_GetPrefPath("music", "MusicPlayer"))
	{
		const fs::path dir = from_utf8(std::string_view(pref));
		SDL_free(pref);
		return dir;
	}
	return fs::current_path();
}

// ---- 全局槽位表：一个 key 一个映射文件/解码线程，多 Decoder 可共享 ----
struct CacheFile {
	fs::path path;
	std::uint64_t key = 0;
	int sample_rate = 0;
	std::uint64_t total_frames = 0;

	hz::mfile_t mf;                  // 析构自动 unmap + close
	char* base = nullptr;            // mf.map() 的映射区（含头）
	std::size_t mapped_bytes = 0;
	bool readonly = false;

	std::atomic<std::uint64_t> written{ 0 };  // 仅完整缓存=total_frames，供探测用
	// 已解码帧区间，按 begin 升序且互不相邻；由 mu 保护。seek 会让后台
	// 从播放头开始解码，因此区间不再是简单的 [0, written)。
	std::vector<std::pair<std::uint64_t, std::uint64_t>> ranges;
	std::atomic<std::uint64_t> priority_request{
		std::numeric_limits<std::uint64_t>::max() };
	std::atomic<bool> stop{ false };
	std::atomic<bool> failed{ false };
	std::atomic<bool> complete{ false };
	std::mutex mu;
	std::condition_variable cv;
	std::thread worker;

	~CacheFile()
	{
		stop.store(true);
		cv.notify_all();
		if (worker.joinable())
			worker.join();   // 必须在非 worker 线程执行（见 decode_worker 注释）
		// 不在此删文件：退出程序时最后一个缓存要保留，供下次启动直接命中。
	}
};

std::mutex g_slot_mu;
// g_slots 持有 CacheFile 的强引用：worker 用裸指针，生命周期只由这里和
// 各 Decoder 的 State 管理，绝不会在 worker 线程内析构 CacheFile。
std::unordered_map<std::uint64_t, std::shared_ptr<CacheFile>> g_slots;
// 单曲槽位：同时最多保留当前 key 的映射；crossfade 期间旧 key 仍在
// Decoder 手中，映射存活，待最后一个 State 释放后回收。
std::uint64_t g_active_key = 0;

using Range = std::pair<std::uint64_t, std::uint64_t>;
constexpr std::uint64_t kNoPriority = std::numeric_limits<std::uint64_t>::max();

// 登记一段已解码数据并合并相邻/重叠区间。重复解码同一段（seek 改顺序时
// 会发生）不会让解码量虚增，读线程仍按区间判断是否就绪。
void add_decoded_range(CacheFile& f, std::uint64_t begin, std::uint64_t end)
{
	if (begin >= end)
		return;
	std::lock_guard<std::mutex> lk(f.mu);
	f.ranges.push_back({ begin, end });
	std::sort(f.ranges.begin(), f.ranges.end());
	std::vector<Range> merged;
	for (const auto& r : f.ranges)
	{
		if (!merged.empty() && r.first <= merged.back().second)
			merged.back().second = std::max(merged.back().second, r.second);
		else
			merged.push_back(r);
	}
	f.ranges.swap(merged);
	f.cv.notify_all();
}

// 从 cursor 起最长连续已解码帧数；读线程一次只copy连续区间。
std::uint64_t contiguous_ready(const std::vector<Range>& ranges,
	std::uint64_t cursor)
{
	std::uint64_t end = cursor;
	for (const auto& r : ranges)
	{
		if (r.first > end)
			break;
		if (r.second > end)
			end = r.second;
	}
	return end - cursor;
}

std::string cache_filename(std::uint64_t key)
{
	char buf[32];
	std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(key));
	return std::string("pcm-") + buf + ".bin";
}

std::string path_string(const fs::path& path)
{
	const auto u8 = path.u8string();
	return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
}

// 用独立的只读映射探测已有缓存是否完整（magic/版本/key/长度/写满标志）。
// 探测用独立 mfile_t，避免与随后的重建共用句柄。
bool probe_cache(const fs::path& path, const CacheHeader& expected,
	std::size_t /*bytes*/, std::uint64_t* written)
{
	// 只读读文件头：用 std::ifstream，避免第二个内存映射与写映射
	// 在同一进程里相互阻塞（Windows FILE_SHARE 语义）。
	std::ifstream in(path_string(path), std::ios::binary);
	if (!in)
		return false;
	CacheHeader disk{};
	in.read(reinterpret_cast<char*>(&disk), sizeof(disk));
	if (in.gcount() != static_cast<std::streamsize>(sizeof(disk)))
		return false;
	const bool ok = std::memcmp(disk.magic, expected.magic, sizeof(expected.magic)) == 0 &&
		disk.version == kCacheVersion &&
		disk.sample_rate == expected.sample_rate &&
		disk.total_frames == expected.total_frames &&
		disk.key_hash == expected.key_hash &&
		disk.written == expected.total_frames;
	if (ok && written)
		*written = disk.written;
	return ok;
}

// 用 hz::mfile_t 映射缓存文件。create=true 时先 ftruncate 到目标大小。
bool map_cache(CacheFile& f, std::size_t bytes, bool create)
{
	// is_shared=true：允许同进程多个 Decoder 同时映射同一缓存文件
	// （crossfade 场景），否则第二个句柄会被 FILE_SHARE 冲突阻塞。
	if (!f.mf.open_m(path_string(f.path), /*is_rdonly=*/!create,
		/*is_shared=*/true, /*is_async=*/false))
		return false;

	if (create)
	{
		if (f.mf.get_file_size() != bytes)
			f.mf.ftruncate_m(static_cast<std::int64_t>(bytes));
		f.mapped_bytes = bytes;
	}
	else
	{
		const std::uint64_t sz = f.mf.get_file_size();
		if (sz < kHeaderBytes)
			return false;
		f.mapped_bytes = static_cast<std::size_t>(sz);
	}
	f.base = f.mf.map(f.mapped_bytes, 0);
	f.readonly = !create;
	return f.base != nullptr;
}

// 后台：用独立 Decoder（关闭自身缓存）把源文件整曲解码进映射。失败时置
// failed，读线程回退到源 Decoder 流式播放——缓存失败不能变播放失败。
// 注意：worker 必须裸指针接收 CacheFile。若持有 shared_ptr，最后一个
// 引用在 worker 自身退出时释放，CacheFile 析构会在 worker 线程里 join
// 自己，直接死锁。强引用统一由 g_slots 持有。
void decode_worker(CacheFile* file, fs::path source,
	int /*sample_rate*/, MidiConfig config, bool midi)
{
	CacheFile& f = *file;
	const auto fail = [&f] {
		f.failed.store(true);
		f.complete = true;
		f.cv.notify_all();
	};
	Decoder raw;
	raw.set_pcm_cache_enabled(false);
	std::string error;
	if (!raw.open(source, &error))
	{
		fail();
		return;
	}
	if (midi)
		raw.set_midi_config(config);
	if (!raw.prepare(&error))
	{
		fail();
		return;
	}

	// 解码顺序：默认从 0 线性推进；一旦收到 seek 请求，先解码
	// [frame, total) 让播放头后方尽快就绪，再回头补 [0, frame)。
	// 期间再次 seek 会在块边界重新定位，已解码区间保留不重复计数。
	std::vector<float> pcm(kChunkFrames * 2);
	std::uint64_t pos = 0;
	std::uint64_t priority = 0;
	bool tail_done = false;
	while (!f.stop.load() && !f.failed.load())
	{
		const std::uint64_t req = f.priority_request.exchange(kNoPriority);
		if (req != kNoPriority && req < f.total_frames)
		{
			priority = req;
			tail_done = false;
			pos = req;
			if (!raw.seek(pos))
			{
				fail();
				return;
			}
		}

		const std::uint64_t target = tail_done ? priority : f.total_frames;
		if (pos >= target)
		{
			if (!tail_done)
			{
				tail_done = true;
				pos = 0;
				if (!raw.seek(0))
				{
					fail();
					return;
				}
				continue;
			}
			break;
		}

		const std::uint64_t want = std::min<std::uint64_t>(kChunkFrames, target - pos);
		const std::uint64_t got = raw.read_stereo(pcm.data(), want);
		if (got == 0)
			break;
		const std::size_t off = kHeaderBytes + static_cast<std::size_t>(pos * 2 * sizeof(float));
		std::memcpy(f.base + off, pcm.data(), static_cast<std::size_t>(got * 2 * sizeof(float)));
		add_decoded_range(f, pos, pos + got);
		pos += got;
	}

	// 没写满整曲（源提前结束/短读）时不能留下「看起来完整」的缓存：
	// 标记 failed 让读线程回退到源流式解码，避免播放被截断。
	std::uint64_t covered = 0;
	{
		std::lock_guard<std::mutex> lk(f.mu);
		for (const auto& r : f.ranges)
			covered += r.second - r.first;
	}
	if (covered < f.total_frames)
		f.failed.store(true);

	// 只有整曲写满才把 header 标为完整，供下次进程启动直接命中。
	auto* header = reinterpret_cast<CacheHeader*>(f.base);
	header->written = covered == f.total_frames ? f.total_frames : 0;
	f.mf.flush(0, kHeaderBytes + static_cast<std::size_t>(f.total_frames * 2 * sizeof(float)));
	f.complete = true;
	f.cv.notify_all();
}

} // namespace

// ---- PcmCache::State ----
struct PcmCache::State::Impl {
	std::shared_ptr<CacheFile> file;
	std::uint64_t cursor = 0;

	// 回退路径：后台解码失败时才创建的流式 Decoder。
	fs::path source;
	int sample_rate = 0;
	bool midi = false;
	MidiConfig config;
	std::unique_ptr<Decoder> fallback;
	std::uint64_t fallback_frame = 0;

	std::uint64_t read(float* out, std::uint64_t frames)
	{
		if (!file || !out || frames == 0)
			return 0;
		CacheFile& f = *file;
		if (cursor >= f.total_frames)
			return 0;
		const std::uint64_t want = std::min<std::uint64_t>(frames, f.total_frames - cursor);

		if (f.failed.load())
		{
			if (!fallback)
			{
				fallback = std::make_unique<Decoder>();
				fallback->set_pcm_cache_enabled(false);
				std::string ignore;
				if (!fallback->open(source, &ignore))
					return 0;
				if (midi)
					fallback->set_midi_config(config);
				if (!fallback->prepare(&ignore))
					return 0;
				if (!fallback->seek(cursor))
					return 0;
				fallback_frame = cursor;
			}
			const std::uint64_t got = fallback->read_stereo(out, want);
			cursor += got;
			fallback_frame = cursor;
			return got;
		}

		std::unique_lock<std::mutex> lk(f.mu);
		// 必须把 complete 纳入唤醒条件：后台解码提前结束（错误/短读）时
		// 区间可能永远覆盖不到 cursor+want，否则读线程会永久阻塞。
		f.cv.wait(lk, [&] {
			return f.stop.load() || f.failed.load() || f.complete ||
				contiguous_ready(f.ranges, cursor) >= want;
			});
		const std::uint64_t available = contiguous_ready(f.ranges, cursor);
		lk.unlock();

		const std::uint64_t give = std::min(want, available);
		if (give == 0)
			return 0;
		const std::size_t off = kHeaderBytes + static_cast<std::size_t>(cursor * 2 * sizeof(float));
		std::memcpy(out, f.base + off, static_cast<std::size_t>(give * 2 * sizeof(float)));
		cursor += give;
		return give;
	}
};

PcmCache::State::State() = default;
PcmCache::State::~State() = default;
PcmCache::State::State(State&&) noexcept = default;
PcmCache::State& PcmCache::State::operator=(State&&) noexcept = default;

std::uint64_t PcmCache::State::read(float* out, std::uint64_t frames)
{
	return impl ? impl->read(out, frames) : 0;
}

bool PcmCache::State::seek(std::uint64_t frame)
{
	if (!impl || !impl->file)
		return false;
	CacheFile& f = *impl->file;
	impl->cursor = std::min<std::uint64_t>(frame, f.total_frames);
	impl->fallback_frame = impl->cursor;   // 下次回退时需重新 seek
	// 后台仍在解码时把播放头作为优先起点：先解出后方区间，避免长曲
	// 跳转后长时间等待线性解码追上播放头。完整缓存无需重排。
	if (!f.complete && !f.failed.load() && impl->cursor < f.total_frames)
		f.priority_request.store(impl->cursor, std::memory_order_release);
	return true;
}

std::uint64_t PcmCache::State::total() const
{
	return impl && impl->file ? impl->file->total_frames : 0;
}

bool PcmCache::State::valid() const
{
	return impl && impl->file != nullptr;
}

std::vector<std::pair<std::uint64_t, std::uint64_t>>
PcmCache::State::decoded_ranges() const
{
	if (!impl || !impl->file)
		return {};
	std::lock_guard<std::mutex> lk(impl->file->mu);
	return impl->file->ranges;
}

void PcmCache::shutdown()
{
	// 在锁内摘下所有槽位，锁外析构：CacheFile 析构会 join worker 并
	// unmap，不能持有 g_slot_mu 做这些耗时操作。保留磁盘文件供重启命中。
	std::vector<std::shared_ptr<CacheFile>> retired;
	{
		std::lock_guard<std::mutex> lk(g_slot_mu);
		retired.reserve(g_slots.size());
		for (auto& slot : g_slots)
			retired.push_back(slot.second);
		g_slots.clear();
		g_active_key = 0;
	}
	for (auto& file : retired)
		file.reset();
}

fs::path PcmCache::directory()
{
	// 只解析一次：SDL_GetBasePath/GetPrefPath 不是为高频并发调用设计的，
	// 而且后台解码线程与主线程可能同时走到这里。
	static const fs::path dir = [] {
		fs::path d = storage_dir() / "pcm-cache";
		std::error_code ec;
		fs::create_directories(d, ec);
		return d;
	}();
	return dir;
}

PcmCache::State PcmCache::open(const fs::path& source, std::uint64_t source_size,
	std::uint64_t source_mtime, int sample_rate, std::uint64_t total_frames,
	bool midi, const MidiConfig* midi_config, std::string* error)
{
	State state;
	state.impl = std::make_unique<State::Impl>();
	auto& impl = *state.impl;

	if (sample_rate <= 0 || total_frames == 0)
		return state;   // 未知长度：不缓存

	const std::uint64_t key = source_key(source, source_size, source_mtime, midi, midi_config);
	const std::size_t bytes = kHeaderBytes +
		static_cast<std::size_t>(total_frames) * 2 * sizeof(float);

	// 同 key 已有存活缓存 → 共享映射，不重复解码。
	std::vector<fs::path> retired_paths;
	std::vector<std::shared_ptr<CacheFile>> retired;
	{
		std::lock_guard<std::mutex> lk(g_slot_mu);
		auto it = g_slots.find(key);
		if (it != g_slots.end())
		{
			impl.file = it->second;
			g_active_key = key;
			return state;
		}
		// 换曲：把无人播放的旧缓存移出表。顺序很重要——先在锁外析构
		// （unmap + join），再删文件；对仍映射的文件调用 DeleteFile 会阻塞。
		for (auto slot = g_slots.begin(); slot != g_slots.end(); )
		{
			if (slot->second.use_count() <= 1)
			{
				retired.push_back(slot->second);
				retired_paths.push_back(slot->second->path);
				slot = g_slots.erase(slot);
			}
			else
				++slot;
		}
		g_active_key = key;
	}
	for (auto& old : retired)
		old.reset();   // 锁外析构：unmap，安全 join（worker 已完成）
	for (const auto& path : retired_paths)
	{
		std::error_code ec;
		fs::remove(path, ec);
	}

	auto file = std::make_shared<CacheFile>();
	file->key = key;
	file->sample_rate = sample_rate;
	file->total_frames = total_frames;
	file->path = PcmCache::directory() / cache_filename(key);

	CacheHeader header{};
	header.sample_rate = static_cast<std::uint32_t>(sample_rate);
	header.total_frames = total_frames;
	header.key_hash = key;

	std::uint64_t disk_written = 0;
	const bool loaded = probe_cache(file->path, header, bytes, &disk_written);
	if (loaded)
	{
		if (!map_cache(*file, bytes, /*create=*/false))
			return state;   // 探测通过却映射失败：降级流式播放
		file->written.store(disk_written);
		file->ranges.emplace_back(0, total_frames);
		file->complete.store(true);
	}
	else
	{
		if (!map_cache(*file, bytes, /*create=*/true))
		{
			if (error)
				*error = "PCM 缓存无法创建（磁盘空间或权限不足），已降级为流式解码";
			return state;
		}
		auto* disk = reinterpret_cast<CacheHeader*>(file->base);
		*disk = header;
		file->mf.flush(0, kHeaderBytes);
		file->written.store(0);
		MidiConfig cfg = midi_config ? *midi_config : MidiConfig{};
		file->worker = std::thread(decode_worker, file.get(), source, sample_rate,
			std::move(cfg), midi);
	}

	{
		std::lock_guard<std::mutex> lk(g_slot_mu);
		g_slots[key] = file;
		g_active_key = key;
	}
	// 清理放到目录函数，避免打开路径上的文件删除阻塞
	impl.file = std::move(file);
	impl.source = source;
	impl.sample_rate = sample_rate;
	impl.midi = midi;
	if (midi && midi_config)
		impl.config = *midi_config;
	return state;
}

} // namespace music::audio
