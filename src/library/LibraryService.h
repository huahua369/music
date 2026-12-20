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

// 一次扫描的分类明细，供「扫描结果」页展示。每类最多保留 kMaxRows
// 条快照（十万首首扫时全量列表没有意义），超出部分只计数量。
struct ScanReport {
	static constexpr std::size_t kMaxRows = 500;
	enum class Persistence { NotRun, Saved, Failed };

	ScanStats stats;
	Persistence persistence = Persistence::NotRun; // 本轮主文件是否已替换，不表示备份已轮换
	std::vector<Track> added;
	std::vector<Track> updated;
	std::vector<Track> removed;   // 已从磁盘消失而删除的记录
	std::vector<Track> missing;   // 目录不可达而保留的记录
	std::size_t added_truncated = 0;
	std::size_t updated_truncated = 0;
	std::size_t removed_truncated = 0;
	std::size_t missing_truncated = 0;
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

	// 扫描深度：true=递归包含所有子目录（默认）；false=仅顶层目录。
	// 切换后下次扫描生效（「仅顶层」时子目录曲目会按移除处理）；随
	// library.json 持久化。scan_async 的补扫轮每轮都会重新取快照。
	void set_scan_recursive(bool on);
	bool scan_recursive() const;

	// ---- 扫描 ----
	// 后台增量扫描所有已添加目录；完成后置 dirty 供 UI 刷新。
	void scan_async();
	// 同步扫描（无头自测用）：扫描 → 尝试落盘 → 立即应用到内存。
	void scan_blocking();
	bool scan_in_progress() const { return scan_in_progress_.load(); }

	// ---- 目录监听（ReadDirectoryChangesW）----
	// start_watching 启动后台线程监视 folders_（跟随增删与扫描深度切换自动重建句柄）；
	// 目录出现变更并静默 1.5 秒后 consume_watch_request() 返回 true 一次，
	// UI 侧据此调用 scan_async() 做增量补扫。析构自动停线程。
	void start_watching();
	void stop_watching();
	bool consume_watch_request() { return watch_request_.exchange(false); }

	// 主线程每帧调用：把后台结果应用到 UI 可见数据，返回是否需要刷新。
	bool consume_dirty();
	ScanStats last_scan_stats() const;
	// 最近一次扫描的分类明细（会话内有效，不持久化）。「扫描结果」页用。
	const ScanReport& last_scan_report() const { return last_report_; }

	// ---- 查询（均在主线程调用）----
	const std::vector<Track>& tracks() const { return tracks_; }
	std::vector<const Track*> search(std::string_view q) const;
	std::vector<const Track*> recently_added(int max) const;
	std::vector<AlbumRef> albums() const;
	std::vector<ArtistRef> artists() const;
	const Track* find_by_id(std::uint64_t id) const;
	// 按 UTF-8 路径查曲目（播放栏拿当前队列项的封面用）。
	const Track* find_by_path(std::string_view utf8_path) const;
	// 疑似重复分组：标题（大小写不敏感）+ 艺术家 + 时长（秒取整）全相同、
	// 且文件存在的曲目成组返回（组间按组内首曲标题排序）。指针指向 tracks_，
	// 下次扫描/load 后失效，UI 须在当次构建内用完。
	struct DuplicateGroup {
		std::vector<const Track*> tracks;
	};
	std::vector<DuplicateGroup> duplicate_groups() const;

	// 用户手动「重新定位」：把 old_path 这条记录改指向 new_path，重新解析
	// 元数据与封面，并保留入库时间 / 播放次数（换路径不该丢用户数据）。
	// 主线程调用。扫库中或扫描结果待应用时拒绝；只有曲库主文件成功保存
	// 才换入新路径。失败保留原记录，并通过 error 说明原因。
	bool relocate(const std::string& old_utf8_path,
		const std::string& new_utf8_path, std::string* error = nullptr);

	// 编辑一条曲目的标签并写回文件：fields 只取标题/艺术家/专辑/专辑艺术家/
	// 流派/年份/音轨号/碟号。先写文件标签，再用候选快照保存曲库；曲库保存
	// 失败时内存记录不变（文件标签已写入，下次扫描会按新标签同步）。
	bool update_tags(std::uint64_t id, const Track& fields,
		std::string* error = nullptr);

	// 更换/移除内嵌封面：先写文件，再用候选快照保存并重新生成缩略图缓存。
	// image_path 为空表示移除内嵌封面（之后可能回退同目录图片，如扫描所示）。
	bool update_cover(std::uint64_t id, const std::string& image_utf8_path,
		std::string* error = nullptr);

private:
	void run_scan(const std::vector<std::string>& folders, bool recursive);
	void watch_loop();
	bool save_to(const std::filesystem::path& path,
		const std::vector<std::string>& folders,
		const std::vector<Track>& tracks, bool scan_recursive);
	// 封面缓存目录 = library.json 同级 covers/（只在主线程入口调用，
	// 避免后台扫描线程与 UI 读 root_ 时竞争）。
	void sync_cover_root();
	static void sort_and_index(std::vector<Track>& tracks,
		std::vector<std::uint64_t>& index);

	std::filesystem::path storage_path_;
	CoverCache covers_;                   // 扫描线程写，UI 只读 load()/has()
	std::vector<std::string> folders_;
	// 用户主动移除的扫描目录（规范化 UTF-8 前缀）。扫描归并时落在这些
	// 前缀下的旧记录按「已移除」处理，而不是「目录不可达→missing 保留」
	// ——目录是用户故意移出范围的，不是临时断开。只增不删（重加目录时
	// 会从列表里抹掉对应前缀），体量极小。
	std::vector<std::string> removed_prefixes_;
	bool scan_recursive_ = true;          // 受 mutex_ 保护（worker 每轮取快照）
	std::vector<Track> tracks_;              // 主线程访问；扫描线程在 mutex_ 内拷贝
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
	ScanReport pending_report_;
	ScanStats last_stats_;
	ScanReport last_report_;                 // 仅主线程读写（consume_dirty 换入）
	mutable std::mutex mutex_;               // 保护扫描快照、待应用结果及其标志
	std::mutex publish_mutex_;               // 串行发布主文件及其备份
	std::thread worker_;
	std::atomic<bool> scan_in_progress_{false};
	std::atomic<bool> rescan_pending_{false}; // 扫描中又点了扫描：结束后补一轮
	std::atomic<bool> dirty_{false};         // 可无锁检查；只在 mutex_ 内置位和清除
	std::thread watch_thread_;
	std::atomic<bool> watching_{false};
	std::atomic<bool> watch_stop_{false};
	std::atomic<bool> watch_request_{false};
};

} // namespace music::library
