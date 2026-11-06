#include "library/LibraryService.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <ctime>
#include <fstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include <nlohmann/json.hpp>
#include <SDL3/SDL.h>

#include "library/MetadataReader.h"
#include "library/Track.h"

namespace music::library {
namespace fs = std::filesystem;
using json = nlohmann::json;

namespace {

constexpr int kSchemaVersion = 1;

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
	t.format = get_or<std::string>(o, "format", {});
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

bool read_json_file(const fs::path& path, json& out)
{
	std::error_code ec;
	if (!fs::exists(path, ec) || ec)
		return false;
	std::ifstream f(path, std::ios::binary);
	if (!f)
		return false;
	try
	{
		f >> out;
	}
	catch (...)
	{
		return false;
	}
	return out.is_object();
}

} // namespace

std::vector<std::string> supported_extensions()
{
	// 只收录当前 Decoder 能播放的格式；Opus 待 opusfile 依赖就位后加入。
	return { ".mp3", ".flac", ".wav", ".ogg", ".oga" };
}

LibraryService::LibraryService() = default;

LibraryService::~LibraryService()
{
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
	// 稳定排序：专辑 → 碟号 → 曲号 → 标题，让歌曲页顺序可预期。
	std::sort(tracks.begin(), tracks.end(),
		[](const Track& a, const Track& b) {
			if (a.album != b.album) return a.album < b.album;
			if (a.disc_no != b.disc_no) return a.disc_no < b.disc_no;
			if (a.track_no != b.track_no) return a.track_no < b.track_no;
			return a.title < b.title;
		});
	index.assign(tracks.size(), 0);
	for (std::size_t i = 0; i < tracks.size(); ++i)
	{
		tracks[i].id = static_cast<std::uint64_t>(i) + 1;
		index[i] = static_cast<std::uint64_t>(i);
	}
}

bool LibraryService::load()
{
	sync_cover_root();

	json j;
	if (!read_json_file(storage_path_, j))
	{
		// 主文件缺失/损坏时尝试上一次的备份，尽量不让用户丢曲库。
		const fs::path bak = fs::path(storage_path_.u8string() + u8".bak");
		if (!read_json_file(bak, j))
			return false;
	}

	try
	{
		const int version = get_or<int>(j, "schema_version", 0);
		if (version > kSchemaVersion)
			return false; // 来自更新版本的文件，不强行解释

		std::vector<std::string> folders;
		if (const auto it = j.find("folders"); it != j.end() && it->is_array())
			for (const auto& f : *it)
				if (f.is_string())
					folders.push_back(f.get<std::string>());

		std::vector<Track> tracks;
		if (const auto it = j.find("tracks"); it != j.end() && it->is_array())
			for (const auto& o : *it)
			{
				Track t = track_from_json(o);
				if (!t.path.empty())
					tracks.push_back(std::move(t));
			}

		std::vector<std::uint64_t> index;
		sort_and_index(tracks, index);

		std::lock_guard<std::mutex> lk(mutex_);
		folders_ = std::move(folders);
		tracks_ = std::move(tracks);
		id_to_index_ = std::move(index);
		return true;
	}
	catch (...)
	{
		return false;
	}
}

bool LibraryService::save_to(const fs::path& path,
	const std::vector<std::string>& folders,
	const std::vector<Track>& tracks) const
{
	try
	{
		json j;
		j["schema_version"] = kSchemaVersion;
		j["saved_at"] = static_cast<std::uint64_t>(std::time(nullptr));
		j["folders"] = folders;
		j["tracks"] = json::array();
		for (const auto& t : tracks)
			j["tracks"].push_back(track_to_json(t));
		// dump() 默认 ensure_ascii=false，中文标题与路径按 UTF-8 原样写入。
		const std::string text = j.dump(2);

		std::error_code ec;
		const fs::path dir = path.parent_path();
		if (!dir.empty())
		{
			fs::create_directories(dir, ec);
			if (ec)
				return false;
		}

		const fs::path tmp = fs::path(path.u8string() + u8".tmp");
		const fs::path bak = fs::path(path.u8string() + u8".bak");
		{
			std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
			if (!f)
				return false;
			f.write(text.data(), static_cast<std::streamsize>(text.size()));
			f.flush();
			if (!f)
				return false;
		}

		// 先留一份旧数据作备份（失败不致命）。
		std::error_code backup_ec;
		if (fs::exists(path, backup_ec))
		{
			fs::remove(bak, backup_ec);
			fs::copy_file(path, bak, fs::copy_options::overwrite_existing,
				backup_ec);
		}

		// C++17 filesystem::rename 的语义是替换已存在目标
		// （Windows 上底层由 MoveFileEx(...REPLACE_EXISTING) 保证）。
		std::error_code rename_ec;
		fs::rename(tmp, path, rename_ec);
		if (rename_ec)
		{
			// 少数文件系统不支持覆盖：删掉旧文件再试一次。
			std::error_code ec2;
			fs::remove(path, ec2);
			fs::rename(tmp, path, ec2);
			if (ec2)
			{
				// 回滚：从备份恢复，避免只留下半个文件。
				std::error_code ec3;
				if (fs::exists(bak, ec3))
					fs::copy_file(bak, path,
						fs::copy_options::overwrite_existing, ec3);
				fs::remove(tmp, ec3);
				return false;
			}
		}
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
	{
		std::lock_guard<std::mutex> lk(mutex_);
		snap = tracks_;
		folders = folders_;
	}
	sync_cover_root();
	return save_to(storage_path_, folders, snap);
}

void LibraryService::add_folder(std::string path)
{
	const fs::path p = fs::weakly_canonical(path_from_utf8(path));
	const std::string s = path_to_utf8(p);
	for (const auto& f : folders_)
		if (f == s)
			return;
	folders_.push_back(s);
}

void LibraryService::remove_folder(const std::string& path)
{
	std::erase_if(folders_, [&](const std::string& f) { return f == path; });
}

void LibraryService::scan_async()
{
	if (scan_in_progress_.exchange(true))
		return; // 已在扫描
	sync_cover_root();
	// 工作线程只拿文件夹快照；结果通过 pending_ 交接给主线程。
	const std::vector<std::string> folders = folders_;
	worker_ = std::thread([this, folders]() {
		run_scan(folders);
		scan_in_progress_.store(false);
		dirty_.store(true);
	});
}

void LibraryService::scan_blocking()
{
	sync_cover_root();
	const std::vector<std::string> folders = folders_;
	run_scan(folders);
	apply_pending();
}

void LibraryService::run_scan(const std::vector<std::string>& folders)
{
	const auto started = std::chrono::steady_clock::now();

	// 旧记录快照（后台只在锁内取一次，之后完全使用局部数据）。
	std::vector<Track> old;
	{
		std::lock_guard<std::mutex> lk(mutex_);
		old = tracks_;
	}
	std::unordered_map<std::string, std::size_t> old_by_path;
	old_by_path.reserve(old.size() * 2 + 1);
	for (std::size_t i = 0; i < old.size(); ++i)
		old_by_path.emplace(old[i].path, i);

	ScanStats stats;
	std::vector<Track> collected;
	collected.reserve(old.size() + 1024);
	std::unordered_set<std::string> seen_paths;   // 本次实际扫描到的文件
	seen_paths.reserve(old.size() * 2 + 1);
	std::vector<std::string> scanned_roots;       // 可访问且已遍历的目录
	const auto extensions = supported_extensions();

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
		for (auto it = fs::recursive_directory_iterator(
				root_path, fs::directory_options::skip_permission_denied, ec);
			it != fs::recursive_directory_iterator(); it.increment(ec))
		{
			if (ec)
			{
				ec.clear();
				continue;
			}
			if (!it->is_regular_file(ec))
				continue;
			const std::string ext = lower(path_to_utf8(it->path().extension()));
			if (std::find(extensions.begin(), extensions.end(), ext) == extensions.end())
				continue;

			std::uint64_t size = 0;
			std::uint64_t mtime = 0;
			{
				std::error_code size_ec;
				size = static_cast<std::uint64_t>(it->file_size(size_ec));
				if (size_ec)
					size = 0;
			}
			{
				std::error_code time_ec;
				const auto ft = fs::last_write_time(it->path(), time_ec);
				if (!time_ec)
				{
					const auto sys =
						std::chrono::clock_cast<std::chrono::system_clock>(ft);
					mtime = static_cast<std::uint64_t>(
						std::chrono::system_clock::to_time_t(sys));
				}
			}

			const std::string utf8_path = path_to_utf8(it->path());
			seen_paths.insert(utf8_path);

			auto found = old_by_path.find(utf8_path);
			if (found != old_by_path.end())
			{
				// 增量判断：路径 + 文件大小 + mtime 都没变就复用旧记录，
				// 完全跳过解码与标签读取，二次扫描会快很多。
				const Track& prev = old[found->second];
				if (size == prev.file_size && mtime == prev.mtime &&
					prev.mtime != 0 && !prev.path.empty())
				{
					Track kept = prev;
					kept.missing = false;
					collected.push_back(std::move(kept));
					++stats.unchanged;
					continue;
				}
				Track fresh = read_metadata(it->path());
				if (!fresh.path.empty())
				{
					// 保留用户数据（添加时间/播放次数），只刷新文件相关字段。
					fresh.added_at = prev.added_at;
					fresh.play_count = prev.play_count;
					fresh.last_played_at = prev.last_played_at;
					collected.push_back(std::move(fresh));
					++stats.updated;
					continue;
				}
			}

			Track fresh = read_metadata(it->path());
			if (!fresh.path.empty())
			{
				collected.push_back(std::move(fresh));
				++stats.added;
			}
		}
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
	for (const auto& prev : old)
	{
		if (seen_paths.find(prev.path) != seen_paths.end())
			continue;
		if (under_scanned_root(prev.path))
		{
			++stats.removed;
		}
		else
		{
			Track kept = prev;
			kept.missing = true;
			collected.push_back(std::move(kept));
		}
	}

	// 封面缩略图同样在后台线程生成：TagLib 提取 → 居中裁方 → 缩放 → PNG。
	// key 由 path+size+mtime 决定，文件变化自动失效；无封面写 .none 哨兵，
	// 二次增量扫描不会重复解码标签。结果随 JSON 一起持久化。
	covers_.reset_counters();
	for (Track& t : collected)
	{
		if (t.missing)
			continue;  // 目录不可达的记录不该被当作「无封面」重算
		t.cover = covers_.ensure(t.path, t.file_size, t.mtime);
	}

	const auto ended = std::chrono::steady_clock::now();
	stats.elapsed_ms =
		std::chrono::duration<double, std::milli>(ended - started).count();

	// 落盘在后台线程完成，且用局部 collected + 本次扫描的 folders 快照，
	// 不占用 mutex_：主线程不会因序列化大曲库而卡在锁上。
	save_to(storage_path_, folders, collected);

	{
		std::lock_guard<std::mutex> lk(mutex_);
		pending_ = std::move(collected);
		pending_stats_ = stats;
	}
}

bool LibraryService::apply_pending()
{
	std::vector<Track> fresh;
	ScanStats stats;
	{
		std::lock_guard<std::mutex> lk(mutex_);
		fresh = std::move(pending_);
		pending_.clear();
		stats = pending_stats_;
	}
	std::vector<std::uint64_t> index;
	sort_and_index(fresh, index);
	tracks_ = std::move(fresh);
	id_to_index_ = std::move(index);
	last_stats_ = stats;
	return true;
}

bool LibraryService::consume_dirty()
{
	if (!dirty_.exchange(false))
		return false;
	return apply_pending();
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
	return out;
}

std::vector<ArtistRef> LibraryService::artists() const
{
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

} // namespace music::library
