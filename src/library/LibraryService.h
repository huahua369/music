#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "library/CoverArt.h"
#include "library/Track.h"

namespace music::library {

// 一次扫描的增量统计，供 UI 提示。
struct ScanStats {
	std::size_t added = 0;      // 新文件
	std::size_t updated = 0;    // size/mtime 变化，重新解析
	std::size_t unchanged = 0;  // 未变化，复用旧记录（不解码）
	std::size_t removed = 0;    // 磁盘上已不存在
	double elapsed_ms = 0.0;
};

// 曲库服务：管理音乐文件夹、后台增量扫描、聚合查询与 JSON 持久化。
//
// 持久化采用单个 JSON 文件（schema_version + folders + tracks），不依赖
// SQLite。写入在后台线程完成（原子替换 + .bak 备份），主线程的查询接口
// 只读内存数据，二者通过「后台产出 pending_ → 主线程 consume_dirty()
// 应用」交接，避免数据竞争。
class LibraryService {
public:
	LibraryService();
	~LibraryService();

	// ---- 存储 ----
	// 显式指定 JSON 路径（自测 / 便携模式）；不设置则用 default_storage_path()。
	// 封面缓存目录同步为同级 covers/。
	void set_storage_path(std::filesystem::path p);
	const std::filesystem::path& storage_path() const { return storage_path_; }
	// 缩略图缓存（UI 用 covers().load(key) 取 RGBA；扫描线程负责写入）。
	const CoverCache& covers() const { return covers_; }
	// 便携模式（程序目录下 portable.flag）→ ./data/library.json；
	// 否则 %APPDATA%/music/MusicPlayer/library.json（SDL_GetPrefPath）。
	static std::filesystem::path default_storage_path();

	// 启动时从 JSON 恢复 folders + tracks；文件不存在或损坏会尝试 .bak，
	// 仍失败则返回 false（保持空曲库，不阻塞启动）。
	bool load();
	// 把当前内存数据写入 JSON（原子写）。通常扫描完成后由后台自动调用。
	bool save();

	// ---- 文件夹 ----
	void add_folder(std::string path);
	void remove_folder(const std::string& path);
	const std::vector<std::string>& folders() const { return folders_; }

	// ---- 扫描 ----
	// 后台增量扫描所有已添加目录；完成后置 dirty 供 UI 刷新。
	void scan_async();
	// 同步扫描（无头自测用）：扫描 → 落盘 → 立即应用到内存。
	void scan_blocking();
	bool scan_in_progress() const { return scan_in_progress_.load(); }

	// 主线程每帧调用：把后台结果应用到 UI 可见数据，返回是否需要刷新。
	bool consume_dirty();
	ScanStats last_scan_stats() const;

	// ---- 查询（均在主线程调用）----
	const std::vector<Track>& tracks() const { return tracks_; }
	std::vector<const Track*> search(std::string_view q) const;
	std::vector<const Track*> recently_added(int max) const;
	std::vector<AlbumRef> albums() const;
	std::vector<ArtistRef> artists() const;
	const Track* find_by_id(std::uint64_t id) const;
	// 按 UTF-8 路径查曲目（播放栏拿当前队列项的封面用）。
	const Track* find_by_path(std::string_view utf8_path) const;

	// 用户手动「重新定位」：把 old_path 这条记录改指向 new_path，重新解析
	// 元数据与封面，并保留入库时间 / 播放次数（换路径不该丢用户数据）。
	// 新文件不存在、不是受支持的音频格式、或新路径已被别的记录占用时返回
	// false，并通过 error 说明原因。成功后立即落盘。
	bool relocate(const std::string& old_utf8_path,
		const std::string& new_utf8_path, std::string* error = nullptr);

private:
	void run_scan(const std::vector<std::string>& folders);
	bool save_to(const std::filesystem::path& path,
		const std::vector<std::string>& folders,
		const std::vector<Track>& tracks) const;
	// 把 pending_ 换入 tracks_（主线程）。返回是否有新数据。
	bool apply_pending();
	// 封面缓存目录 = library.json 同级 covers/（只在主线程入口调用，
	// 避免后台扫描线程与 UI 读 root_ 时竞争）。
	void sync_cover_root();
	static void sort_and_index(std::vector<Track>& tracks,
		std::vector<std::uint64_t>& index);

	std::filesystem::path storage_path_;
	CoverCache covers_;                   // 扫描线程写，UI 只读 load()/has()
	std::vector<std::string> folders_;
	std::vector<Track> tracks_;              // 仅主线程读写
	std::vector<std::uint64_t> id_to_index_;
	// albums() / artists() 的聚合结果缓存。10 万首时每次调用都要完整扫一遍
	// tracks_ 建 map 再排序（实测约 0.6 s），而扫描之外曲库基本不变。
	// albums()/artists() 返回拷贝，缓存只省聚合本身。
	mutable std::vector<AlbumRef> albums_cache_;
	mutable bool albums_dirty_ = true;
	mutable std::vector<ArtistRef> artists_cache_;
	mutable bool artists_dirty_ = true;
	void invalidate_aggregates() const
	{
		albums_dirty_ = true;
		artists_dirty_ = true;
	}
	std::vector<Track> pending_;             // 后台写、主线程取
	ScanStats pending_stats_;
	ScanStats last_stats_;
	mutable std::mutex mutex_;               // 保护 pending_ / load 快照
	std::thread worker_;
	std::atomic<bool> scan_in_progress_{false};
	std::atomic<bool> dirty_{false};
};

} // namespace music::library
