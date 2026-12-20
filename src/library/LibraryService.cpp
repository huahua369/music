#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include "library/LibraryService.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include <nlohmann/json.hpp>
#include <SDL3/SDL.h>

#include "library/MetadataReader.h"
#include "library/MidiMetadata.h"
#include "library/Track.h"
#include "storage/StagedJsonBackup.h"

namespace music::library {
namespace fs = std::filesystem;
using json = nlohmann::json;

namespace {

constexpr int kSchemaVersion = 1;

// 明细快照：拷贝进报告（上限内），collected 里的本体随后照常搬移。
void report_push(std::vector<Track>& rows, std::size_t& truncated, const Track& t)
{
	if (rows.size() < ScanReport::kMaxRows)
		rows.push_back(t);
	else
		++truncated;
}

// MIDI 走独立元数据路径：只解析 SMF，不创建渲染器。
bool midi_extension(const std::filesystem::path& path)
{
	std::string ext = path_to_utf8(path.extension());
	for (char& c : ext)
		c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	return ext == ".mid" || ext == ".midi";
}

// 一个文件的耗时部分：读标签（TagLib）+ 生成封面缩略图（stb）。
// 串行/并行两条路径共用，保证两条路径产出的记录完全一致。
// 线程安全：read_metadata 只碰传入路径，CoverCache 的 key 由
// path+size+mtime 决定，不同文件不会写同一个 PNG。
void run_scan_job(const std::filesystem::path& path, CoverCache& covers,
	Track& out, bool& ok)
{
	out = midi_extension(path) ? read_midi_metadata(path) : read_metadata(path);
	ok = !out.path.empty();
	if (!ok)
		return;
	out.cover = covers.ensure(out.path, out.file_size, out.mtime);
}

// 扫描线程数：文件少时单线程（省掉建线程的开销），否则取 4 与硬件并发
// 的较小值——标签解码是 IO + CPU 混合，线程再多收益就摊平了，反而让
// 机械硬盘频繁寻道。环境变量 MUSIC_SCAN_THREADS 可强制指定（1 = 串行，
// 便于对比性能，也方便机械盘用户限制并发 IO）。
unsigned scan_thread_count(std::size_t file_count)
{
	if (file_count < 8)
		return 1;
	if (const char* env = SDL_getenv("MUSIC_SCAN_THREADS"))
	{
		const int v = std::atoi(env);
		if (v >= 1 && v <= 8)
			return static_cast<unsigned>(v);
	}
	const unsigned hw = std::thread::hardware_concurrency();
	const unsigned cap = hw == 0 ? 2 : std::min(4u, hw);
	return cap == 0 ? 1 : cap;
}

std::string lower(std::string s)
{
	for (char& c : s)
		c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	return s;
}

// 容错取值：字段缺失或类型不符都回退到默认值，避免损坏的 JSON 让启动崩溃。
template <class T>
T get_or(const json& o, const char* key, T fallback)
{
	try
	{
		if (!o.is_object())
			return fallback;
		auto it = o.find(key);
		if (it == o.end())
			return fallback;
		return it->get<T>();
	}
	catch (...)
	{
		return fallback;
	}
}

json track_to_json(const Track& t)
{
	json o;
	o["path"] = t.path;
	o["title"] = t.title;
	o["artist"] = t.artist;
	o["album"] = t.album;
	o["album_artist"] = t.album_artist;
	o["genre"] = t.genre;
	o["year"] = t.year;
	o["track_no"] = t.track_no;
	o["disc_no"] = t.disc_no;
	o["duration_ms"] = t.duration_ms;
	o["cover"] = t.cover;
	o["sample_rate"] = t.sample_rate;
	o["channels"] = t.channels;
	o["bitrate"] = t.bitrate;
	o["rg_gain"] = t.rg_track_gain;
	o["rg_checked"] = t.rg_checked ? 1 : 0;
	o["format"] = t.format;
	o["file_size"] = t.file_size;
	o["mtime"] = t.mtime;
	o["added_at"] = t.added_at;
	o["missing"] = t.missing ? 1 : 0;
	o["play_count"] = t.play_count;
	o["last_played_at"] = t.last_played_at;
	return o;
}

Track track_from_json(const json& o)
{
	Track t;
	t.path = get_or<std::string>(o, "path", {});
	if (t.path.empty())
		return t;
	t.title = get_or<std::string>(o, "title", {});
	t.artist = get_or<std::string>(o, "artist", {});
	t.album = get_or<std::string>(o, "album", {});
	t.album_artist = get_or<std::string>(o, "album_artist", {});
	t.genre = get_or<std::string>(o, "genre", {});
	t.year = get_or<int>(o, "year", 0);
	t.track_no = get_or<int>(o, "track_no", 0);
	t.disc_no = get_or<int>(o, "disc_no", 0);
	t.duration_ms = get_or<double>(o, "duration_ms", 0.0);
	t.cover = get_or<std::string>(o, "cover", {});
	t.sample_rate = get_or<int>(o, "sample_rate", 0);
	t.channels = get_or<int>(o, "channels", 0);
	t.bitrate = get_or<int>(o, "bitrate", 0);
	t.rg_track_gain = get_or<float>(o, "rg_gain", 0.0f);
	t.rg_checked = get_or<int>(o, "rg_checked", 0) != 0;
	t.format = get_or<std::string>(o, "format", {});
	// 旧版 JSON 没有 format 字段：从路径扩展名回填（带点小写，与
	// read_metadata 的口径一致），下次保存时随 JSON 写回。
	if (t.format.empty())
		t.format = lower(path_to_utf8(
			path_from_utf8(t.path).extension()));
	t.file_size = get_or<std::uint64_t>(o, "file_size", 0);
	t.mtime = get_or<std::uint64_t>(o, "mtime", 0);
	t.added_at = get_or<std::uint64_t>(o, "added_at", 0);
	t.missing = get_or<int>(o, "missing", 0) != 0;
	t.play_count = get_or<int>(o, "play_count", 0);
	t.last_played_at = get_or<std::uint64_t>(o, "last_played_at", 0);
	if (t.title.empty())
		t.title = t.path;
	return t;
}

enum class JsonRead { Invalid, Object, Unavailable };

JsonRead read_json_file(const fs::path& path, json& out)
{
	std::error_code ec;
	const auto status = fs::status(path, ec);
	if (status.type() == fs::file_type::not_found)
		return JsonRead::Invalid;
	if (ec || !fs::is_regular_file(status))
		return JsonRead::Unavailable;
	std::ifstream f(path, std::ios::binary);
	if (!f)
		return JsonRead::Unavailable;
	try
	{
		// 仍用整块读取和 c_str() 快速路径（Debug 的迭代器开销较大）。
		std::string text;
		f.seekg(0, std::ios::end);
		const std::streamoff size = f.tellg();
		if (size < 0 || std::cmp_greater(size, text.max_size()))
			return JsonRead::Unavailable;
		text.resize(static_cast<std::size_t>(size));
		f.seekg(0, std::ios::beg);
		if (!f.read(text.data(), size) || f.peek() != std::char_traits<char>::eof() ||
			!f.eof() || f.bad())
			return JsonRead::Unavailable; // 不能把短读当成已确认的坏文件
		if (text.find('\0') != std::string::npos)
			return JsonRead::Invalid; // 解析器会把原始 NUL 当作 EOF
		out = json::parse(text.c_str());
	}
	catch (const json::parse_error&)
	{
		return JsonRead::Invalid;
	}
	catch (...)
	{
		return JsonRead::Unavailable;
	}
	return out.is_object() ? JsonRead::Object : JsonRead::Invalid;
}

bool is_future_library(const json& data)
{
	const auto version = data.find("schema_version");
	if (version == data.end())
		return false;
	if (version->is_number_unsigned())
		return version->get<std::uint64_t>() > kSchemaVersion;
	if (version->is_number_integer())
		return version->get<std::int64_t>() > kSchemaVersion;
	// 兼容旧读取器对 2.0 / 2e0 等版本的拒读，避免先窄化到 int。
	return version->is_number_float() && version->get<double>() >= kSchemaVersion + 1;
}

using storage::BackupCandidate;

BackupCandidate read_backup_candidate(const fs::path& path)
{
	json data;
	const auto result = read_json_file(path, data);
	if (result != JsonRead::Object)
		return result == JsonRead::Invalid ? BackupCandidate::Unusable : BackupCandidate::Unavailable;
	if (is_future_library(data))
		return BackupCandidate::Future;
	const auto version = data.find("schema_version");
	if (version != data.end() &&
		(!version->is_number_integer() || (*version != 0 && *version != kSchemaVersion)))
		return BackupCandidate::Unusable;

	const auto nonempty_string = [](const json& value)
	{
		return value.is_string() && !value.get_ref<const std::string&>().empty();
	};
	const auto tracks = data.find("tracks");
	if (tracks == data.end() || !tracks->is_array())
		return BackupCandidate::Unusable;
	for (const auto& track : *tracks)
	{
		const auto media_path = track.find("path");
		if (media_path == track.end() || !nonempty_string(*media_path))
			return BackupCandidate::Unusable;
	}
	const auto folders = data.find("folders");
	if (folders != data.end() && (!folders->is_array() ||
		!std::all_of(folders->begin(), folders->end(), nonempty_string)))
		return BackupCandidate::Unusable;
	const auto recursive = data.find("scan_recursive");
	return recursive == data.end() || recursive->is_boolean()
		? BackupCandidate::Valid : BackupCandidate::Unusable;
}

// 主暂存文件不用创建子目录；备份暂存失败仍可以完成一次安全的保存。
class StagedLibraryWrite {
public:
	StagedLibraryWrite() = default;
	StagedLibraryWrite(const StagedLibraryWrite&) = delete;
	StagedLibraryWrite& operator=(const StagedLibraryWrite&) = delete;

	bool write(const fs::path& dir, const std::string& text)
	{
		const auto start = static_cast<std::uint32_t>(SDL_GetTicksNS());
		for (std::uint32_t attempt = 0; attempt < 4; ++attempt)
		{
			path_ = dir / (".mt" + std::to_string(start + attempt));
			std::ofstream f(path_, std::ios::binary | std::ios::noreplace);
			if (!f)
				continue;
			owns_file_ = true;
			f.write(text.data(), static_cast<std::streamsize>(text.size()));
			f.close();
			return static_cast<bool>(f);
		}
		return false;
	}

	bool publish(const fs::path& target)
	{
		std::error_code ec;
		fs::rename(path_, target, ec);
		if (!ec)
			owns_file_ = false;
		return !ec;
	}

	~StagedLibraryWrite()
	{
		if (owns_file_)
		{
			std::error_code ec;
			fs::remove(path_, ec);
		}
	}

private:
	fs::path path_;
	bool owns_file_ = false;
};

} // namespace

std::vector<std::string> supported_extensions()
{
	// 只收录当前 Decoder 能播放的格式（与 Decoder::open 的分支保持一致）。
	// MIDI 由自研算法合成渲染，无外部运行时依赖。
	// .m4a/.wma 走 Media Foundation（系统自带媒体源与解码器）。裸
	// ADTS .aac 文件罕见且 MF 的 ADTS 媒体源实测会在第 ~3 帧后提前报
	// EOS，残缺支持比不支持更糟，故不收录。
	return { ".mp3", ".flac", ".wav", ".ogg", ".oga", ".opus", ".m4a",
		".wma", ".mid", ".midi" };
}

LibraryService::LibraryService() = default;

LibraryService::~LibraryService()
{
	stop_watching();
	if (worker_.joinable())
		worker_.join();
}

fs::path LibraryService::default_storage_path()
{
	// 程序目录下有 portable.flag 时走便携模式：数据放在 .\data\library.json。
	if (const char* base = SDL_GetBasePath())
	{
		const fs::path exe_dir = path_from_utf8(std::string_view(base));
		std::error_code ec;
		if (fs::exists(exe_dir / "portable.flag", ec))
			return exe_dir / "data" / "library.json";
	}
	// 常规：%APPDATA%\music\MusicPlayer\library.json（SDL 负责创建目录）。
	if (char* pref = SDL_GetPrefPath("music", "MusicPlayer"))
	{
		const fs::path dir = path_from_utf8(std::string_view(pref));
		SDL_free(pref);
		return dir / "library.json";
	}
	return fs::path("library.json");
}

void LibraryService::set_storage_path(fs::path p)
{
	storage_path_ = std::move(p);
	sync_cover_root();
}

void LibraryService::sync_cover_root()
{
	if (storage_path_.empty())
		storage_path_ = default_storage_path();
	const fs::path dir = storage_path_.parent_path();
	covers_.set_root(dir.empty() ? fs::path("covers") : dir / "covers");
}

void LibraryService::sort_and_index(std::vector<Track>& tracks,
	std::vector<std::uint64_t>& index)
{
	// 排序键：专辑 → 碟号 → 曲号 → 标题，让歌曲页顺序可预期。
	// 直接 std::sort(Track) 在 10 万首规模要搬走上百 MB 数据（每个 Track
	// 有 8 个 std::string）；改成先排 4 字节索引、再按顺序一次性搬移，
	// 比较次数不变但每次只移动 4 字节，且搬移阶段是顺序写、cache 友好。
	std::vector<std::uint32_t> order(tracks.size());
	for (std::uint32_t i = 0; i < order.size(); ++i)
		order[i] = i;
	std::sort(order.begin(), order.end(),
		[&tracks](std::uint32_t a, std::uint32_t b) {
			const Track& x = tracks[a];
			const Track& y = tracks[b];
			if (x.album != y.album) return x.album < y.album;
			if (x.disc_no != y.disc_no) return x.disc_no < y.disc_no;
			if (x.track_no != y.track_no) return x.track_no < y.track_no;
			if (x.title != y.title) return x.title < y.title;
			// 键完全相同（同一张专辑的同名曲目）时按原顺序，结果确定、
			// 且与 std::stable_sort 等价 —— 重新扫描不会打乱已有次序。
			return a < b;
		});

	std::vector<Track> sorted;
	sorted.reserve(tracks.size());
	for (const std::uint32_t i : order)
		sorted.push_back(std::move(tracks[i]));
	tracks = std::move(sorted);

	index.resize(tracks.size());
	for (std::size_t i = 0; i < tracks.size(); ++i)
	{
		tracks[i].id = static_cast<std::uint64_t>(i) + 1;
		index[i] = static_cast<std::uint64_t>(i);
	}
}

bool LibraryService::load()
{
	sync_cover_root();

	const bool profile = SDL_getenv("MUSIC_LIB_PROFILE") != nullptr;
	const std::uint64_t t_parse = profile ? SDL_GetTicks() : 0;
	json j;
	if (read_json_file(storage_path_, j) != JsonRead::Object)
	{
		// 主文件缺失/损坏时尝试上一次的备份，尽量不让用户丢曲库。
		const fs::path bak = fs::path(storage_path_.u8string() + u8".bak");
		if (read_json_file(bak, j) != JsonRead::Object)
			return false;
	}

	try
	{
		if (is_future_library(j))
			return false; // 来自更新版本的文件，不强行解释
		const std::uint64_t t_parsed = profile ? SDL_GetTicks() : 0;

		std::vector<std::string> folders;
		if (const auto it = j.find("folders"); it != j.end() && it->is_array())
			for (const auto& f : *it)
				if (f.is_string() && !f.get_ref<const std::string&>().empty())
					folders.push_back(f.get<std::string>());

		std::vector<Track> tracks;
		tracks.reserve(j["tracks"].size());
		if (const auto it = j.find("tracks"); it != j.end() && it->is_array())
			for (const auto& o : *it)
			{
				Track t = track_from_json(o);
				if (!t.path.empty())
					tracks.push_back(std::move(t));
			}
		const std::uint64_t t_fields = profile ? SDL_GetTicks() : 0;

		std::vector<std::uint64_t> index;
		sort_and_index(tracks, index);
		if (profile)
			std::fprintf(stderr,
				"[profile] library parse=%llums fields=%llums sort=%llums (%zu tracks)\n",
				static_cast<unsigned long long>(t_parsed - t_parse),
				static_cast<unsigned long long>(t_fields - t_parsed),
				static_cast<unsigned long long>(SDL_GetTicks() - t_fields),
				tracks.size());

		std::lock_guard<std::mutex> lk(mutex_);
		folders_ = std::move(folders);
		scan_recursive_ = get_or<bool>(j, "scan_recursive", true);
		tracks_ = std::move(tracks);
		id_to_index_ = std::move(index);
		invalidate_aggregates();
		return true;
	}
	catch (...)
	{
		return false;
	}
}

bool LibraryService::save_to(const fs::path& path,
	const std::vector<std::string>& folders,
	const std::vector<Track>& tracks, bool scan_recursive)
{
	try
	{
		std::error_code ec;
		const fs::path dir = path.parent_path();
		if (!dir.empty())
		{
			fs::create_directories(dir, ec);
			if (ec)
				return false;
		}

		const fs::path bak = fs::path(path.u8string() + u8".bak");
		StagedLibraryWrite next;
		{
			json j;
			j["schema_version"] = kSchemaVersion;
			j["saved_at"] = static_cast<std::uint64_t>(std::time(nullptr));
			j["folders"] = folders;
			j["scan_recursive"] = scan_recursive;
			j["tracks"] = json::array();
			for (const auto& t : tracks)
				j["tracks"].push_back(track_to_json(t));
			// dump() 默认 ensure_ascii=false，中文标题与路径按 UTF-8 原样写入。
			if (!next.write(dir, j.dump(2)))
				return false;
		}

		// 显式保存和扫描可以分别准备快照；同一实例只能串行发布。
		std::lock_guard<std::mutex> lock(publish_mutex_);
		storage::StagedJsonBackup staged;
		if (!staged.may_replace_primary(path, bak, read_backup_candidate))
			return false;
		if (!next.publish(path))
			return false;
		staged.publish_backup(bak);
		return true;
	}
	catch (...)
	{
		return false;
	}
}

bool LibraryService::save()
{
	std::vector<Track> snap;
	std::vector<std::string> folders;
	bool recursive = true;
	{
		std::lock_guard<std::mutex> lk(mutex_);
		snap = tracks_;
		folders = folders_;
		recursive = scan_recursive_;
	}
	if (storage_path_.empty())
		sync_cover_root();
	return save_to(storage_path_, folders, snap, recursive);
}

void LibraryService::add_folder(std::string path)
{
	const fs::path p = fs::weakly_canonical(path_from_utf8(path));
	const std::string s = path_to_utf8(p);
	// 补扫的 worker 线程会在锁内拷贝 folders_ 快照，增删必须持锁。
	std::lock_guard<std::mutex> lk(mutex_);
	// 目录被重新加入：撤销之前的「移除」标记，恢复正常的扫描语义。
	std::erase_if(removed_prefixes_, [&](const std::string& pre)
	{
		return pre == s;
	});
	for (const auto& f : folders_)
		if (f == s)
			return;
	folders_.push_back(s);
}

void LibraryService::remove_folder(const std::string& path)
{
	const fs::path p = fs::weakly_canonical(path_from_utf8(path));
	const std::string prefix = path_to_utf8(p);
	std::lock_guard<std::mutex> lk(mutex_);
	std::erase_if(folders_, [&](const std::string& f) { return f == prefix; });
	if (std::find(removed_prefixes_.begin(), removed_prefixes_.end(), prefix) ==
		removed_prefixes_.end())
		removed_prefixes_.push_back(prefix);
	// 正在扫描时本轮用的是旧快照，结束后靠补扫按新范围重新归并。
	if (scan_in_progress_.load())
		rescan_pending_.store(true);
}

void LibraryService::set_scan_recursive(bool on)
{
	std::lock_guard<std::mutex> lk(mutex_);
	scan_recursive_ = on;
}

bool LibraryService::scan_recursive() const
{
	std::lock_guard<std::mutex> lk(mutex_);
	return scan_recursive_;
}

void LibraryService::scan_async()
{
	if (scan_in_progress_.exchange(true))
	{
		// 已在扫描：标记结束后补一轮，保证本次选的文件夹也被扫到，
		// 而不是把请求静默吞掉。
		rescan_pending_.store(true);
		return;
	}
	sync_cover_root();
	// 上一轮扫描线程函数已返回但从未 join（join 只在析构）——直接对
	// joinable 的 std::thread 赋值会 std::terminate，第二次扫描必崩。
	// 此时线程逻辑已结束，join 立即返回，只是收尸。
	if (worker_.joinable())
		worker_.join();
	worker_ = std::thread([this]() {
		for (;;)
		{
			// 每轮开始都在锁内取最新快照：补扫时包含后选的目录与
			// 中途切换的扫描深度。
			std::vector<std::string> folders;
			bool recursive = true;
			{
				std::lock_guard<std::mutex> lk(mutex_);
				folders = folders_;
				recursive = scan_recursive_;
			}
			run_scan(folders, recursive);
			if (!rescan_pending_.exchange(false))
				break;
		}
		scan_in_progress_.store(false);
	});
}

void LibraryService::scan_blocking()
{
	sync_cover_root();
	std::vector<std::string> folders;
	bool recursive = true;
	{
		std::lock_guard<std::mutex> lk(mutex_);
		folders = folders_;
		recursive = scan_recursive_;
	}
	run_scan(folders, recursive);
	consume_dirty();
}

void LibraryService::start_watching()
{
	if (watching_.exchange(true))
		return;
	watch_stop_.store(false);
	if (watch_thread_.joinable())
		watch_thread_.join();
	watch_thread_ = std::thread([this]() { watch_loop(); });
}

void LibraryService::stop_watching()
{
	watch_stop_.store(true);
	if (watch_thread_.joinable())
		watch_thread_.join();
	watching_.store(false);
}

#if defined(_WIN32)
namespace {

struct WatchHandle {
	HANDLE dir = INVALID_HANDLE_VALUE;
	HANDLE event = nullptr;
	OVERLAPPED ov{};
	std::vector<char> buffer;
	bool pending = false;
};

void close_watch_handle(WatchHandle& h)
{
	if (h.dir != INVALID_HANDLE_VALUE)
	{
		if (h.pending)
		{
			CancelIoEx(h.dir, &h.ov);
			if (h.event)
				WaitForSingleObject(h.event, 1000);
		}
		CloseHandle(h.dir);
		h.dir = INVALID_HANDLE_VALUE;
	}
	if (h.event)
	{
		CloseHandle(h.event);
		h.event = nullptr;
	}
	h.pending = false;
}

bool issue_watch_read(WatchHandle& h, bool recursive)
{
	ResetEvent(h.event);
	h.ov = {};
	h.ov.hEvent = h.event;
	h.pending = ReadDirectoryChangesW(h.dir, h.buffer.data(),
		static_cast<DWORD>(h.buffer.size()), recursive ? TRUE : FALSE,
		FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME |
			FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_SIZE,
		nullptr, &h.ov, nullptr) != FALSE;
	return h.pending;
}

} // namespace
#endif

void LibraryService::watch_loop()
{
#if defined(_WIN32)
	constexpr std::size_t kMaxWatchedFolders = 48;
	HANDLE stop_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
	std::vector<std::unique_ptr<WatchHandle>> handles;
	std::vector<std::string> watched;
	bool watched_recursive = true;
	bool have_snapshot = false;
	bool dirty = false;
	auto last_change = std::chrono::steady_clock::now();

	auto rebuild = [&]() {
		for (auto& h : handles)
			close_watch_handle(*h);
		handles.clear();
		{
			std::lock_guard<std::mutex> lk(mutex_);
			watched = folders_;
			watched_recursive = scan_recursive_;
		}
		if (watched.size() > kMaxWatchedFolders)
			watched.resize(kMaxWatchedFolders);
		have_snapshot = true;
		for (const std::string& folder : watched)
		{
			auto h = std::make_unique<WatchHandle>();
			h->buffer.resize(64 * 1024);
			h->dir = CreateFileW(path_from_utf8(folder).c_str(), FILE_LIST_DIRECTORY,
				FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
				OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr);
			if (h->dir == INVALID_HANDLE_VALUE)
				continue;   // 目录暂不可用（如移动硬盘未接入）：跳过本次，下次快照变化时重试
			h->event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
			if (!h->event || !issue_watch_read(*h, watched_recursive))
			{
				close_watch_handle(*h);
				continue;
			}
			handles.push_back(std::move(h));
		}
	};
	rebuild();

	while (!watch_stop_.load())
	{
		{
			std::vector<std::string> cur;
			bool cur_recursive = true;
			{
				std::lock_guard<std::mutex> lk(mutex_);
				cur = folders_;
				cur_recursive = scan_recursive_;
			}
			if (cur.size() > kMaxWatchedFolders)
				cur.resize(kMaxWatchedFolders);
			if (!have_snapshot || cur != watched || cur_recursive != watched_recursive)
				rebuild();
		}

		HANDLE waits[MAXIMUM_WAIT_OBJECTS];
		std::vector<WatchHandle*> pending_list;
		int count = 0;
		waits[count++] = stop_event;
		for (auto& h : handles)
		{
			if (h->pending && count < static_cast<int>(MAXIMUM_WAIT_OBJECTS))
			{
				waits[count++] = h->event;
				pending_list.push_back(h.get());
			}
		}
		const DWORD rc = WaitForMultipleObjects(static_cast<DWORD>(count), waits, FALSE, 1000);
		if (rc == WAIT_OBJECT_0)
			break;
		if (rc >= WAIT_OBJECT_0 + 1 && rc < WAIT_OBJECT_0 + 1 + pending_list.size())
		{
			WatchHandle* h = pending_list[rc - (WAIT_OBJECT_0 + 1)];
			DWORD bytes = 0;
			const BOOL ok = GetOverlappedResult(h->dir, &h->ov, &bytes, FALSE);
			h->pending = false;
			if (ok && bytes > 0)
			{
				dirty = true;
				last_change = std::chrono::steady_clock::now();
			}
			if (!ok)
				have_snapshot = false;   // 句柄损坏（如目录被删）：下一轮重建
			else if (!issue_watch_read(*h, watched_recursive))
				have_snapshot = false;
		}
		if (dirty && std::chrono::steady_clock::now() - last_change >= std::chrono::milliseconds(1500))
		{
			watch_request_.store(true);
			dirty = false;
		}
	}

	for (auto& h : handles)
		close_watch_handle(*h);
	if (stop_event)
		CloseHandle(stop_event);
#else
	while (!watch_stop_.load())
		std::this_thread::sleep_for(std::chrono::milliseconds(200));
#endif
}

void LibraryService::run_scan(const std::vector<std::string>& folders, bool recursive)
{
	const auto started = std::chrono::steady_clock::now();

	// 旧记录快照（后台只在锁内取一次，之后完全使用局部数据）。
	std::vector<Track> old;
	std::vector<std::string> removed_roots;
	{
		std::lock_guard<std::mutex> lk(mutex_);
		old = tracks_;
		removed_roots = removed_prefixes_;
	}
	std::unordered_map<std::string, std::size_t> old_by_path;
	old_by_path.reserve(old.size() * 2 + 1);
	for (std::size_t i = 0; i < old.size(); ++i)
		old_by_path.emplace(old[i].path, i);

	ScanStats stats;

	// 第一次遍历只做目录枚举 + stat（纯 IO、顺序快），把真正耗时的
	// 「读标签 + 解封面」丢进任务表，后面交给线程池并行处理。
	struct ScanJob {
		std::filesystem::path path;
		std::string utf8;
		std::uint64_t size = 0;
		std::uint64_t mtime = 0;
		std::size_t prev = static_cast<std::size_t>(-1);  // old 下标，-1 = 新文件
		bool reuse = false;      // size/mtime 未变，可直接复用旧记录
		Track result;            // 线程内产出
		bool ok = false;
	};
	std::vector<ScanJob> jobs;
	jobs.reserve(old.size() + 1024);
	std::unordered_set<std::string> seen_paths;   // 本次实际扫描到的文件
	seen_paths.reserve(old.size() * 2 + 1);
	std::vector<std::string> scanned_roots;       // 可访问且已遍历的目录
	const auto extensions = supported_extensions();

	// 单个目录项的处理体：递归 / 仅顶层两条枚举路径共用，保证口径一致。
	auto process_entry = [&](const fs::directory_entry& entry)
	{
		std::error_code entry_ec;
		if (!entry.is_regular_file(entry_ec))
			return;
		const std::string ext = lower(path_to_utf8(entry.path().extension()));
		if (std::find(extensions.begin(), extensions.end(), ext) == extensions.end())
			return;

		std::uint64_t size = 0;
		std::uint64_t mtime = 0;
		{
			std::error_code size_ec;
			size = static_cast<std::uint64_t>(entry.file_size(size_ec));
			if (size_ec)
				size = 0;
		}
		{
			std::error_code time_ec;
			const auto ft = fs::last_write_time(entry.path(), time_ec);
			if (!time_ec)
			{
				const auto sys =
					std::chrono::clock_cast<std::chrono::system_clock>(ft);
				mtime = static_cast<std::uint64_t>(
					std::chrono::system_clock::to_time_t(sys));
			}
		}

		const std::string utf8_path = path_to_utf8(entry.path());
		// 两个根目录嵌套覆盖时（如同时加了 E:\Music 与 E:\Music\子目录），
		// 同一文件只生成一个任务，否则会重复入库。
		if (!seen_paths.insert(utf8_path).second)
			return;

		ScanJob job;
		job.path = entry.path();
		job.utf8 = utf8_path;
		job.size = size;
		job.mtime = mtime;

		auto found = old_by_path.find(utf8_path);
		if (found != old_by_path.end())
		{
			// 增量判断：路径 + 文件大小 + mtime 都没变就复用旧记录，
			// 完全跳过解码与标签读取，二次扫描会快很多很多。
			// rg_checked：老曲库升级拿 RG 值需要重读一次标签——未标记的
			// 旧记录不复用（一次性全量重扫，之后恢复增量）。
			const Track& prev = old[found->second];
			job.prev = found->second;
			if (size == prev.file_size && mtime == prev.mtime &&
				prev.mtime != 0 && !prev.path.empty() && prev.rg_checked)
			{
				job.reuse = true;
				job.result = prev;
				job.result.missing = false;
				job.ok = true;
			}
		}
		jobs.push_back(std::move(job));
	};

	for (const auto& root : folders)
	{
		const fs::path root_path = path_from_utf8(root);
		std::error_code root_ec;
		// 目录临时不可达（移动硬盘断开 / 路径被删）时不纳入本次扫描，
		// 否则会把该目录下的整批记录误判为「已删除」并写进 JSON。
		if (!fs::exists(root_path, root_ec) ||
			!fs::is_directory(root_path, root_ec))
			continue;
		scanned_roots.push_back(root);

		std::error_code ec;
		if (recursive)
		{
			for (auto it = fs::recursive_directory_iterator(
					root_path, fs::directory_options::skip_permission_denied, ec);
				it != fs::recursive_directory_iterator(); it.increment(ec))
			{
				if (ec)
				{
					ec.clear();
					continue;
				}
				process_entry(*it);
			}
		}
		else
		{
			// 仅顶层目录：子目录整体不进入曲库范围；之前递归扫进来的
			// 子目录曲目会在归并阶段按「已移除」处理。
			for (auto it = fs::directory_iterator(
					root_path, fs::directory_options::skip_permission_denied, ec);
				it != fs::directory_iterator(); it.increment(ec))
			{
				if (ec)
				{
					ec.clear();
					continue;
				}
				process_entry(*it);
			}
		}
	}

	// ---- 并行阶段：读标签 + 封面缩略图 ----
	// read_metadata 内部是 TagLib + stb，单文件独占，互不共享状态；
	// 封面缓存 key 由 path+size+mtime 决定，不同文件不会写同一个 PNG。
	covers_.reset_counters();
	const auto worker_count = scan_thread_count(jobs.size());
	if (worker_count <= 1)
	{
		for (auto& job : jobs)
		{
			if (job.reuse)
				continue;
			run_scan_job(job.path, covers_, job.result, job.ok);
		}
	}
	else
	{
		std::atomic<std::size_t> next{0};
		std::vector<std::thread> pool;
		pool.reserve(worker_count);
		for (unsigned t = 0; t < worker_count; ++t)
		{
			pool.emplace_back([&jobs, &next, this]()
			{
				for (;;)
				{
					const std::size_t i = next.fetch_add(1, std::memory_order_relaxed);
					if (i >= jobs.size())
						return;
					ScanJob& job = jobs[i];
					// 未变化的曲目连封面 stat 都省掉（key 只由 path+size+mtime 决定）。
					if (job.reuse)
						continue;
					run_scan_job(job.path, covers_, job.result, job.ok);
				}
			});
		}
		for (auto& th : pool)
			th.join();
	}

	// ---- 归并阶段：按任务顺序汇总，统计口径与串行版完全一致 ----
	std::vector<Track> collected;
	collected.reserve(jobs.size() + old.size());
	ScanReport report;
	for (auto& job : jobs)
	{
		if (!job.ok || job.result.path.empty())
			continue;
		Track& t = job.result;
		if (job.reuse)
		{
			collected.push_back(std::move(t));
			++stats.unchanged;
			continue;
		}
		if (job.prev == static_cast<std::size_t>(-1))
		{
			++stats.added;
			report_push(report.added, report.added_truncated, t);
		}
		else
		{
			// 保留用户数据（添加时间/播放次数），只刷新文件相关字段。
			const Track& prev = old[job.prev];
			t.added_at = prev.added_at;
			t.play_count = prev.play_count;
			t.last_played_at = prev.last_played_at;
			++stats.updated;
			report_push(report.updated, report.updated_truncated, t);
		}
		collected.push_back(std::move(t));
	}

	// 旧记录里本次没扫到的：
	//  · 属于「可访问且已遍历」的目录 → 文件确实没了，删除；
	//  · 属于「不可访问」的目录 → 保留并标记 missing，绝不因一次临时
	//    不可达就清空曲库（那会被 JSON 持久化成不可逆的数据丢失）。
	auto under_scanned_root = [&](const std::string& p)
	{
		for (const auto& r : scanned_roots)
		{
			if (p.size() < r.size() || p.compare(0, r.size(), r) != 0)
				continue;
			if (p.size() == r.size() || p[r.size()] == '\\' || p[r.size()] == '/')
				return true;
		}
		return false;
	};
	// 用户主动移除的目录：记录按「已移除」清掉，而不是当成目录不可达。
	auto under_removed_root = [&](const std::string& p)
	{
		for (const auto& r : removed_roots)
		{
			if (p.size() < r.size() || p.compare(0, r.size(), r) != 0)
				continue;
			if (p.size() == r.size() || p[r.size()] == '\\' || p[r.size()] == '/')
				return true;
		}
		return false;
	};
	for (const auto& prev : old)
	{
		if (seen_paths.find(prev.path) != seen_paths.end())
			continue;
		if (under_removed_root(prev.path) || under_scanned_root(prev.path))
		{
			++stats.removed;
			report_push(report.removed, report.removed_truncated, prev);
		}
		else
		{
			Track kept = prev;
			kept.missing = true;
			report_push(report.missing, report.missing_truncated, kept);
			collected.push_back(std::move(kept));
		}
	}

	// 封面缩略图已在并行阶段随元数据一起生成（TagLib 提取 → 居中裁方 →
	// 缩放 → PNG）。key 由 path+size+mtime 决定，文件变化自动失效；
	// 无封面写 .none 哨兵，二次增量扫描不会重复解码标签。
	const auto ended = std::chrono::steady_clock::now();
	stats.elapsed_ms =
		std::chrono::duration<double, std::milli>(ended - started).count();

	// 落盘在后台线程完成，且用局部 collected + 本次扫描的 folders 快照，
	// 不占用 mutex_：主线程不会因序列化大曲库而卡在锁上。
	// 磁盘内容与本轮的扫描深度一致；保存失败也交付本轮的内存结果。
	report.persistence = save_to(storage_path_, folders, collected, recursive)
		? ScanReport::Persistence::Saved : ScanReport::Persistence::Failed;

	report.stats = stats;
	{
		std::lock_guard<std::mutex> lk(mutex_);
		pending_ = std::move(collected);
		pending_report_ = std::move(report);
		dirty_.store(true);
	}
}

bool LibraryService::consume_dirty()
{
	if (!dirty_.load())
		return false;

	std::vector<Track> fresh;
	ScanReport report;
	{
		std::lock_guard<std::mutex> lk(mutex_);
		// 报告、曲目和标志一起取走；补扫不能在这之间再发布一轮。
		fresh.swap(pending_);
		report = std::move(pending_report_);
		dirty_.store(false);
	}
	std::vector<std::uint64_t> index;
	sort_and_index(fresh, index);
	{
		std::lock_guard<std::mutex> lk(mutex_);
		tracks_.swap(fresh);
		last_stats_ = report.stats;
	}
	id_to_index_ = std::move(index);
	invalidate_aggregates();
	last_report_ = std::move(report);
	return true;
}

ScanStats LibraryService::last_scan_stats() const
{
	std::lock_guard<std::mutex> lk(mutex_);
	return last_stats_;
}

std::vector<const Track*> LibraryService::search(std::string_view q) const
{
	std::vector<const Track*> out;
	out.reserve(tracks_.size());
	const std::string needle = lower(std::string(q));
	for (const auto& t : tracks_)
	{
		if (needle.empty())
		{
			out.push_back(&t);
			continue;
		}
		const std::string hay = lower(t.title + " " + t.artist + " " + t.album);
		if (hay.find(needle) != std::string::npos)
			out.push_back(&t);
	}
	return out;
}

std::vector<const Track*> LibraryService::recently_added(int max) const
{
	std::vector<const Track*> out;
	out.reserve(tracks_.size());
	for (const auto& t : tracks_)
		out.push_back(&t);
	std::sort(out.begin(), out.end(), [](const Track* a, const Track* b) {
		if (a->added_at != b->added_at)
			return a->added_at > b->added_at;
		return a->id > b->id;
	});
	if (max > 0 && out.size() > static_cast<std::size_t>(max))
		out.resize(static_cast<std::size_t>(max));
	return out;
}

std::vector<AlbumRef> LibraryService::albums() const
{
	if (!albums_dirty_)
		return albums_cache_;

	std::unordered_map<std::string, AlbumRef> map;
	for (const auto& t : tracks_)
	{
		const std::string key = t.album + "\x1f" + t.album_artist;
		AlbumRef& a = map[key];
		if (a.title.empty())
		{
			a.title = t.album;
			a.artist = t.album_artist.empty() ? t.artist : t.album_artist;
			a.year = t.year;
		}
		// 专辑封面取第一首带封面的曲目；缓存文件若已丢失，UI 载入失败会
		// 自动回退到标题哈希底色，不影响列表构建。
		if (a.cover.empty() && !t.cover.empty())
			a.cover = t.cover;
		a.track_count += 1;
		a.duration_ms += t.duration_ms;
	}
	std::vector<AlbumRef> out;
	out.reserve(map.size());
	for (auto& kv : map)
		out.push_back(std::move(kv.second));
	std::sort(out.begin(), out.end(), [](const AlbumRef& a, const AlbumRef& b) {
		return a.title < b.title;
	});
	albums_cache_ = out;
	albums_dirty_ = false;
	return out;
}

std::vector<ArtistRef> LibraryService::artists() const
{
	if (!artists_dirty_)
		return artists_cache_;

	std::unordered_map<std::string, ArtistRef> map;
	for (const auto& t : tracks_)
	{
		const std::string name = t.artist.empty() ? "未知艺术家" : t.artist;
		ArtistRef& a = map[name];
		if (a.name.empty())
			a.name = name;
		a.track_count += 1;
		a.duration_ms += t.duration_ms;
	}
	std::vector<ArtistRef> out;
	out.reserve(map.size());
	for (auto& kv : map)
		out.push_back(std::move(kv.second));
	std::sort(out.begin(), out.end(), [](const ArtistRef& a, const ArtistRef& b) {
		return a.name < b.name;
	});
	artists_cache_ = out;
	artists_dirty_ = false;
	return out;
}

const Track* LibraryService::find_by_id(std::uint64_t id) const
{
	if (id == 0 || id > id_to_index_.size())
		return nullptr;
	const std::uint64_t pos = id_to_index_[static_cast<std::size_t>(id) - 1];
	if (pos >= tracks_.size())
		return nullptr;
	return &tracks_[pos];
}

const Track* LibraryService::find_by_path(std::string_view utf8_path) const
{
	if (utf8_path.empty())
		return nullptr;
	for (const auto& t : tracks_)
		if (std::string_view(t.path) == utf8_path)
			return &t;
	return nullptr;
}

std::vector<LibraryService::DuplicateGroup> LibraryService::duplicate_groups() const
{
	std::unordered_map<std::string, std::size_t> bucket_of;
	std::vector<DuplicateGroup> groups;
	for (const Track& t : tracks_)
	{
		if (t.missing || t.title.empty())
			continue;
		const std::string key = lower(t.title) + '\x1f' + lower(t.artist) + '\x1f' +
			std::to_string(std::llround(t.duration_ms / 1000.0));
		const auto it = bucket_of.find(key);
		if (it == bucket_of.end())
		{
			bucket_of.emplace(key, groups.size());
			groups.push_back(DuplicateGroup{ { &t } });
		}
		else
		{
			groups[it->second].tracks.push_back(&t);
		}
	}
	std::vector<DuplicateGroup> dups;
	for (auto& g : groups)
	{
		if (g.tracks.size() > 1)
			dups.push_back(std::move(g));
	}
	std::sort(dups.begin(), dups.end(), [](const DuplicateGroup& a, const DuplicateGroup& b) {
		if (a.tracks.size() != b.tracks.size())
			return a.tracks.size() > b.tracks.size();
		return lower(a.tracks.front()->title) < lower(b.tracks.front()->title);
	});
	return dups;
}

bool LibraryService::relocate(const std::string& old_path,
	const std::string& new_path, std::string* error)
{
	auto fail = [error](const char* message)
	{
		if (error)
			*error = message;
		return false;
	};
	if (old_path.empty() || new_path.empty())
		return fail("路径为空");
	if (old_path == new_path)
		return fail("路径没有变化");

	// 扫描只从主线程启动，worker 结束前还可能发布一份旧路径快照。
	if (scan_in_progress() || dirty_.load())
		return fail("请等扫描刷新");

	const fs::path target = path_from_utf8(new_path);
	std::error_code ec;
	if (!fs::is_regular_file(target, ec))
		return fail("新位置没有这个文件");
	// 扩展名白名单：指到 txt 之类会让播放器拿解码器去啃非音频，直接拒绝。
	const std::string ext = lower(path_to_utf8(target.extension()));
	const auto exts = supported_extensions();
	if (std::find(exts.begin(), exts.end(), ext) == exts.end())
		return fail("不是受支持的音频格式");

	auto it = std::find_if(tracks_.begin(), tracks_.end(),
		[&old_path](const Track& t) { return t.path == old_path; });
	if (it == tracks_.end())
		return fail("曲库里没有这条记录");
	for (const Track& t : tracks_)
		if (t.path == new_path)
			return fail("这个文件已经在曲库里了");

	Track fresh = midi_extension(target) ? read_midi_metadata(target) : read_metadata(target);
	if (fresh.path.empty())
		return fail("无法读取文件信息");

	// 换的是文件位置，不是身份：入库时间与播放统计要跟着走。
	fresh.added_at = it->added_at;
	fresh.play_count = it->play_count;
	fresh.last_played_at = it->last_played_at;
	fresh.missing = false;
	fresh.cover = covers_.ensure(fresh.path, fresh.file_size, fresh.mtime);

	// 用候选快照写盘；失败不会改动曲目、ID 或聚合缓存。
	const auto position = static_cast<std::size_t>(it - tracks_.begin());
	auto candidate = tracks_;
	candidate[position] = std::move(fresh);
	// 新文件的标题/专辑可能和旧记录不同，排序与 id 重新算一遍，
	// 否则 UI 按 index 取的曲目会对错行。
	std::vector<std::uint64_t> index;
	sort_and_index(candidate, index);
	if (!save_to(storage_path_, folders_, candidate, scan_recursive_))
		return fail("曲库未保存");

	tracks_.swap(candidate);
	id_to_index_.swap(index);
	invalidate_aggregates();
	return true;
}

bool LibraryService::update_tags(std::uint64_t id, const Track& fields,
	std::string* error)
{
	auto fail = [error](const std::string& message)
	{
		if (error)
			*error = message;
		return false;
	};
	if (scan_in_progress() || dirty_.load())
		return fail("请等扫描刷新");

	auto it = std::find_if(tracks_.begin(), tracks_.end(),
		[id](const Track& t) { return t.id == id; });
	if (it == tracks_.end())
		return fail("曲库里没有这条记录");
	if (it->missing)
		return fail("文件当前缺失，无法编辑标签");

	const fs::path target = path_from_utf8(it->path);
	if (midi_extension(target))
		return fail("MIDI 文件不支持标签编辑");

	Track wanted = fields;
	wanted.year = std::clamp(wanted.year, 0, 9999);
	wanted.track_no = std::clamp(wanted.track_no, 0, 9999);
	wanted.disc_no = std::clamp(wanted.disc_no, 0, 9999);

	std::string write_error;
	if (!write_tags(target, wanted, &write_error))
		return fail(write_error);

	// 写标签会改文件大小/时间：同步进候选记录，增量扫描就不会拿旧指纹比对。
	std::error_code ec;
	auto candidate = tracks_;
	Track& rec = candidate[static_cast<std::size_t>(it - tracks_.begin())];
	rec.title = wanted.title;
	rec.artist = wanted.artist;
	rec.album = wanted.album;
	rec.album_artist = wanted.album_artist;
	rec.genre = wanted.genre;
	rec.year = wanted.year;
	rec.track_no = wanted.track_no;
	rec.disc_no = wanted.disc_no;
	rec.file_size = static_cast<std::uint64_t>(fs::file_size(target, ec));
	if (!ec)
	{
		auto ftime = fs::last_write_time(target, ec);
		if (!ec)
		{
			const auto sys =
				std::chrono::clock_cast<std::chrono::system_clock>(ftime);
			rec.mtime = static_cast<std::uint64_t>(
				std::chrono::system_clock::to_time_t(sys));
		}
	}
	std::vector<std::uint64_t> index;
	sort_and_index(candidate, index);
	if (!save_to(storage_path_, folders_, candidate, scan_recursive_))
		return fail("标签已写入文件，但曲库保存失败；重新扫描后会同步");
	tracks_.swap(candidate);
	id_to_index_.swap(index);
	invalidate_aggregates();
	return true;
}

bool LibraryService::update_cover(std::uint64_t id, const std::string& image_utf8_path,
	std::string* error)
{
	auto fail = [error](const std::string& message)
	{
		if (error)
			*error = message;
		return false;
	};
	if (scan_in_progress() || dirty_.load())
		return fail("请等扫描刷新");

	auto it = std::find_if(tracks_.begin(), tracks_.end(),
		[id](const Track& t) { return t.id == id; });
	if (it == tracks_.end())
		return fail("曲库里没有这条记录");
	if (it->missing)
		return fail("文件当前缺失，无法更换封面");

	const fs::path target = path_from_utf8(it->path);
	if (midi_extension(target))
		return fail("MIDI 文件不支持封面编辑");

	std::vector<std::uint8_t> bytes;
	std::string mime;
	if (!image_utf8_path.empty())
	{
		const fs::path image = path_from_utf8(image_utf8_path);
		const std::string ext = lower(path_to_utf8(image.extension()));
		if (ext == ".png")
			mime = "image/png";
		else if (ext == ".jpg" || ext == ".jpeg")
			mime = "image/jpeg";
		else
			return fail("仅支持 PNG / JPG 图片");
		std::error_code ec;
		const auto size = fs::file_size(image, ec);
		if (ec || size < 64 || size > 20ULL * 1024 * 1024)
			return fail("图片文件不可读或大小不合适（64B–20MiB）");
		std::ifstream in(image, std::ios::binary);
		if (!in)
			return fail("图片文件不可读");
		bytes.resize(static_cast<std::size_t>(size));
		if (!in.read(reinterpret_cast<char*>(bytes.data()),
			static_cast<std::streamsize>(bytes.size())))
			return fail("图片文件不可读");
	}

	std::string write_error;
	if (!write_cover(target, bytes, mime, &write_error))
		return fail(write_error);

	std::error_code ec;
	auto candidate = tracks_;
	Track& rec = candidate[static_cast<std::size_t>(it - tracks_.begin())];
	rec.file_size = static_cast<std::uint64_t>(fs::file_size(target, ec));
	if (!ec)
	{
		auto ftime = fs::last_write_time(target, ec);
		if (!ec)
		{
			const auto sys =
				std::chrono::clock_cast<std::chrono::system_clock>(ftime);
			rec.mtime = static_cast<std::uint64_t>(
				std::chrono::system_clock::to_time_t(sys));
		}
	}
	rec.cover = covers_.ensure(rec.path, rec.file_size, rec.mtime);
	std::vector<std::uint64_t> index;
	sort_and_index(candidate, index);
	if (!save_to(storage_path_, folders_, candidate, scan_recursive_))
		return fail("封面已写入文件，但曲库保存失败；重新扫描后会同步");
	tracks_.swap(candidate);
	id_to_index_.swap(index);
	invalidate_aggregates();
	return true;
}

} // namespace music::library
