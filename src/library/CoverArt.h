#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <list>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace music::library {

// 8-bit RGBA，行紧密排列（stride = width * 4）。
struct RgbaImage {
	int width = 0;
	int height = 0;
	std::vector<std::uint8_t> pixels;

	bool empty() const { return pixels.empty() || width <= 0 || height <= 0; }
};

// ---- 底层图片工具（stb 实现集中在 CoverArt.cpp 一个 TU 内）----

// 从音频文件提取封面图片的原始字节（JPEG/PNG 等，交给 decode_thumbnail）。
// 优先 TagLib 的通用 complexProperties("PICTURE")，覆盖 ID3v2 APIC、
// FLAC Picture、Vorbis METADATA_BLOCK_PICTURE、MP4 covr；无内嵌封面时
// 回退同目录 cover.jpg / folder.jpg / front.jpg / <stem>.jpg|.png。
// path 是 std::filesystem::path，Windows 下 TagLib 自动走 wchar_t* 重载。
std::vector<std::uint8_t> extract_cover_bytes(const std::filesystem::path& path);

// 解码任意 stb_image 支持的图片 → RGBA → 居中裁成正方形 → 缩放到 size×size。
bool decode_thumbnail(const std::vector<std::uint8_t>& encoded, int size,
	RgbaImage& out);

// 从磁盘读取缓存 PNG（用内存读，避开 Windows 中文路径的 char* 限制）。
bool load_rgba(const std::filesystem::path& path, RgbaImage& out);
// 写 PNG 缓存（stbi_write_png_to_func + std::ofstream，同样支持中文路径）。
bool write_png(const std::filesystem::path& path, const RgbaImage& image);

// ---- 缩略图磁盘缓存 ----
//
// 缓存文件名 = hex(FNV-1a 64 of "path:mtime:size") + ".png"，纯 ASCII，
// 因此中文音频路径不会带来文件名/编码问题；文件变化会自动产生新 key。
// 无封面的文件写同名 ".png.none" 哨兵，避免每次扫描都重新解码标签。
// 缓存目录默认与 library.json 同级（covers/），由 LibraryService 设置。
class CoverCache {
public:
	static constexpr int kThumbSize = 256;
	// 解码后的 RGBA 也做 LRU：256×256×4 ≈ 256 KiB/张，64 张约 16 MiB，
	// 与 UI 侧纹理软上限一致。磁盘 PNG 仍是权威副本，内存条目随时可丢弃。
	static constexpr std::size_t kMaxMemoryImages = 64;

	// 换库时清空内存表，避免相同哈希命中旧库的图像。
	void set_root(std::filesystem::path root)
	{
		std::lock_guard<std::mutex> lock(memory_mutex_);
		root_ = std::move(root);
		memory_lru_.clear();
		memory_index_.clear();
	}
	const std::filesystem::path& root() const { return root_; }

	// 生成/复用缩略图，返回缓存文件名（如 "9f4c...png"）；无封面返回空串。
	// audio_utf8 为 UTF-8 路径；size/mtime 用于让文件变化自动失效。
	std::string ensure(const std::string& audio_utf8,
		std::uint64_t file_size, std::uint64_t mtime);

	// 已知 key 是否对应一个真实存在的缓存文件。
	bool has(std::string_view key) const;
	// 把 key 拼成完整路径（只接受本模块产出的纯 ASCII key）。
	std::filesystem::path path_of(std::string_view key) const;
	// UI 用：读取缩略图 RGBA。命中内存 LRU 时不读盘；失败返回空。
	RgbaImage load(std::string_view key) const;
	// 磁盘缓存被重建后调用，丢掉该 key 的旧解码结果。
	void invalidate(std::string_view key) const;

	// 计数器：扫描线程池里会被并发累加，故用原子变量。
	std::size_t generated() const { return generated_.load(); }
	std::size_t reused() const { return reused_.load(); }
	std::size_t missing() const { return missing_.load(); }
	void reset_counters() { generated_ = 0; reused_ = 0; missing_ = 0; }

	// 内存 LRU 统计（设置页展示 + 回归断言）。
	std::size_t memory_live() const;
	std::size_t memory_evicted() const;
	std::size_t memory_hits() const;
	std::size_t memory_misses() const;

private:
	using MemoryList = std::list<std::pair<std::string, RgbaImage>>;
	using MemoryIndex = std::unordered_map<std::string, MemoryList::iterator>;

	std::filesystem::path root_;
	std::atomic<std::size_t> generated_{0};
	std::atomic<std::size_t> reused_{0};
	std::atomic<std::size_t> missing_{0};

	// 表头是最近使用；map 存 list 迭代器做到 O(1) 命中与淘汰。
	mutable std::mutex memory_mutex_;
	mutable MemoryList memory_lru_;
	mutable MemoryIndex memory_index_;
	mutable std::size_t memory_evicted_ = 0;
	mutable std::size_t memory_hits_ = 0;
	mutable std::size_t memory_misses_ = 0;
};

} // namespace music::library
