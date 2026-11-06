#pragma once

#include <cstddef>
#include <cstdint>
#include <random>
#include <string>
#include <vector>

namespace music::playback {

struct Track {
	std::string path;   // UTF-8
	std::string title;  // 当前取文件名（不含扩展名）
};

// 当前会话的播放队列。曲库接入后，数据库查询结果仍通过它驱动播放。
// 只被 UI 线程访问，因此不加锁。
class PlayQueue {
public:
	static constexpr std::size_t npos = static_cast<std::size_t>(-1);

	void add(std::string path);
	// 在 index 之前插入（index 越界则追加到末尾）。若插入位置在当前曲目
	// 之前或正好等于当前曲目，当前索引随之后移，保证仍指向同一首歌。
	void insert(std::size_t index, std::string path);
	// 移除指定位置。移除当前曲目后 current 指向原位置上的下一首，
	// 队列被清空时回到 npos。
	bool remove(std::size_t index);
	// 把 from 处的曲目移动到最终位置 to（to 是移动完成后该曲目的下标）。
	// 当前曲目跟着一起搬家，保证播放的不换歌。
	bool move(std::size_t from, std::size_t to);
	// 曲目文件被移动/重命名后换掉队列里的旧路径（同一首可能入队多次）。
	// 顺序与当前索引不变，因此不更新 revision。
	void replace_path(const std::string& old_path, const std::string& new_path);
	void clear();

	bool empty() const { return tracks_.empty(); }
	std::size_t size() const { return tracks_.size(); }
	const Track& at(std::size_t index) const { return tracks_[index]; }
	const std::vector<Track>& tracks() const { return tracks_; }

	std::size_t current_index() const { return current_; }
	const Track* current() const;

	void set_current(std::size_t index);
	bool next();
	bool previous();

	// 随机播放：一轮内不重复；repeat_all 时播完一轮自动开启下一轮。
	// 上一首按本轮的播放历史回退（与顺序模式的 previous 语义不同）。
	bool next_shuffle(bool repeat_all);
	bool previous_shuffle();
	// 队列内容或当前曲目被外部改动后重置随机状态。
	void reset_shuffle();

	// ---- 交叉淡化的预取（引擎要提前解码下一首）----
	// 预取下一首但不切换：顺序模式 = current+1（列表循环则回绕）；
	// 随机模式提前做一次不重复抽选并缓存（重复询问返回同一首，不会
	// 因每帧询问而换目标）。返回 nullptr 表示没有下一首。
	const Track* peek_next(bool shuffle, bool repeat_all);
	// 引擎已在播放预取的那首（淡化转正）时，把队列状态对齐过去：
	// 设 current、随机模式标记已播。预取已失效（队列或当前曲目变过）
	// 返回 false，不做任何改动。
	bool adopt_peeked();
	// adopt_peeked 失败时的兜底：按路径找到对应曲目并对齐。shuffle 为
	// true 时同样标记已播（随机一轮内不重复）。找不到返回 false。
	bool adopt_path(const std::string& path, bool shuffle);

	// 结构变化（增删/清空）时递增，用于让列表控件重建行。
	std::uint64_t revision() const { return revision_; }

private:
	// 采纳某个索引为当前曲目（adopt_peeked / adopt_path 共用）：
	// 不走 set_current——那会重置随机状态，丢掉本轮的已播标记与回退历史。
	// shuffle 为 true 时把该曲目记入本轮已播（随机一轮内不重复）。
	void adopt_index(std::size_t index, bool shuffle);

	std::vector<Track> tracks_;
	std::size_t current_ = npos;
	std::uint64_t revision_ = 0;
	// 随机播放状态（只在 UI 线程访问）。
	std::vector<std::size_t> shuffle_history_;   // 本轮已播放的索引栈
	std::vector<unsigned char> shuffle_played_;  // 按队列索引标记，队列变化即失效
	std::mt19937 rng_;
	// 预取的下一首（交叉淡化）。队列/当前曲目一变就失效。
	std::size_t peeked_ = npos;
	bool peeked_shuffle_ = false;
};

// 从 UTF-8 路径提取不带扩展名的文件名；尽量不依赖本地代码页。
std::string title_from_path(const std::string& path);

} // namespace music::playback
