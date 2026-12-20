// CoverArt.cpp: 内嵌封面提取 + 缩略图磁盘缓存。
//
// 设计要点：
//  · TagLib 2.x 的 File::complexProperties("PICTURE") 是跨格式统一接口，
//    ID3v2 APIC / FLAC Picture / Vorbis METADATA_BLOCK_PICTURE / MP4 covr
//    都会映射成 VariantMap { data: ByteVector, mimeType, pictureType, ... }，
//    无需为每个格式写一套解析。
//  · stb_image / stb_image_resize2 / stb_image_write 的实现全部在本 TU 展开，
//    其它模块只通过 CoverArt.h 的普通函数使用，避免重复展开实现体。
//  · 所有磁盘 IO 走 std::filesystem::path + std::fstream（宽路径），
//    图片解码/编码走内存，因此中文目录不会踩 char* 代码页的坑。

#include "library/CoverArt.h"

// 第三方 header-only 实现体：MSVC 下会有一批无害告警，局部抑制保持构建干净。
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable: 4100 4127 4189 4244 4245 4456 4457 4701 4702 4706 4996)
#endif
// vgui 依赖的 libovg 已经展开过 stb_image_write 的实现，这里必须用内部链接，
// 否则链接期出现 LNK2005 重复符号。三个库统一加 STATIC 宏。
#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#include <stb_image.h>
#define STB_IMAGE_WRITE_STATIC
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include <stb_image_write.h>
#define STB_IMAGE_RESIZE_STATIC
#define STB_IMAGE_RESIZE_IMPLEMENTATION
#include <stb_image_resize2.h>
#ifdef _MSC_VER
#pragma warning(pop)
#endif

#include <taglib/fileref.h>
#include <taglib/tbytevector.h>
#include <taglib/tfile.h>
#include <taglib/tmap.h>
#include <taglib/tstring.h>
#include <taglib/tvariant.h>

#include "library/Track.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <string>

namespace music::library {
namespace {

namespace fs = std::filesystem;

std::uint64_t fnv1a_64(std::string_view s)
{
	std::uint64_t h = 14695981039346656037ull;
	for (unsigned char c : s)
	{
		h ^= c;
		h *= 1099511628211ull;
	}
	return h;
}

std::string make_key(const std::string& path, std::uint64_t size,
	std::uint64_t mtime)
{
	std::string seed = path;
	seed += ':';
	seed += std::to_string(size);
	seed += ':';
	seed += std::to_string(mtime);
	char buf[17] = {};
	std::snprintf(buf, sizeof(buf), "%016llx",
		static_cast<unsigned long long>(fnv1a_64(seed)));
	return std::string(buf) + ".png";
}

// key 只允许 [0-9a-f]{16}.png，防止意外拼出目录穿越路径。
bool valid_key(std::string_view key)
{
	if (key.size() != 20 || key.substr(16) != ".png")
		return false;
	for (char c : key.substr(0, 16))
	{
		if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')))
			return false;
	}
	return true;
}

bool read_file(const fs::path& p, std::vector<std::uint8_t>& out)
{
	std::error_code ec;
	const auto n = fs::file_size(p, ec);
	if (ec || n == 0 || n > 64u * 1024u * 1024u)
		return false;
	std::ifstream f(p, std::ios::binary);
	if (!f)
		return false;
	out.resize(static_cast<std::size_t>(n));
	return static_cast<bool>(f.read(
		reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(n)));
}

bool write_file(const fs::path& p, const std::uint8_t* data, std::size_t n)
{
	std::ofstream f(p, std::ios::binary | std::ios::trunc);
	if (!f)
		return false;
	f.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(n));
	return static_cast<bool>(f);
}

void png_write_callback(void* context, void* data, int size)
{
	auto* buf = static_cast<std::vector<std::uint8_t>*>(context);
	const auto* bytes = static_cast<const std::uint8_t*>(data);
	if (size > 0 && bytes)
		buf->insert(buf->end(), bytes, bytes + size);
}

// 同目录外部封面回退：常见播放器/抓轨工具生成的命名。
std::vector<std::uint8_t> read_sidecar(const fs::path& audio)
{
	const fs::path dir = audio.parent_path();
	const std::string stem = path_to_utf8(audio.stem());
	static constexpr std::array<const char*, 12> kNames = {
		"cover.jpg", "cover.jpeg", "cover.png",
		"folder.jpg", "folder.jpeg", "folder.png",
		"front.jpg", "front.png", "albumart.jpg", "albumart.png",
		"Cover.jpg", "Folder.jpg",
	};
	std::vector<fs::path> candidates;
	candidates.reserve(kNames.size() + 2);
	for (const char* name : kNames)
		candidates.push_back(dir / name);
	if (!stem.empty())
	{
		// stem 是 UTF-8：必须经 path_from_utf8 还原成宽路径，直接把
		// std::string 交给 fs::path 会按本地代码页（GBK）解释中文，
		// 得到无效路径并可能触发异常 / 长时间的网络路径解析。
		candidates.push_back(dir / path_from_utf8(stem + ".jpg"));
		candidates.push_back(dir / path_from_utf8(stem + ".png"));
	}

	for (const auto& p : candidates)
	{
		std::error_code ec;
		if (!fs::is_regular_file(p, ec) || ec)
			continue;
		std::vector<std::uint8_t> bytes;
		if (read_file(p, bytes) && bytes.size() > 64)
			return bytes;
	}
	return {};
}

// 从 TagLib 的 PICTURE 属性里挑一张：Front Cover 优先，其次任意一张。
std::vector<std::uint8_t> embedded_picture(const fs::path& path)
{
	TagLib::FileRef ref(path.c_str());
	if (ref.isNull() || !ref.file())
		return {};

	const auto props = ref.file()->complexProperties(
		TagLib::String("PICTURE", TagLib::String::UTF8));
	std::vector<std::uint8_t> fallback;
	for (const auto& m : props)
	{
		const auto it = m.find(TagLib::String("data", TagLib::String::UTF8));
		if (it == m.end())
			continue;
		const TagLib::ByteVector bv = it->second.toByteVector();
		if (bv.isEmpty() || bv.size() < 64)
			continue;
		std::vector<std::uint8_t> bytes(
			reinterpret_cast<const std::uint8_t*>(bv.data()),
			reinterpret_cast<const std::uint8_t*>(bv.data()) + bv.size());

		const auto type_it = m.find(
			TagLib::String("pictureType", TagLib::String::UTF8));
		const bool front = type_it != m.end() &&
			type_it->second.toString().upper() == TagLib::String("FRONT COVER");
		if (front)
			return bytes;
		if (fallback.empty())
			fallback = std::move(bytes);
	}
	return fallback;
}

} // namespace

std::vector<std::uint8_t> extract_cover_bytes(const fs::path& path)
{
	std::vector<std::uint8_t> bytes;
	std::string ext = path_to_utf8(path.extension());
	for (char& c : ext)
		c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));

	// 只有这些容器格式的内嵌封面走 TagLib。WAV 的 RIFF/ID3v2 分块在部分
	// 编码器产出的文件上会让 TagLib 的 complexProperties 长时间阻塞，
	// 而 WAV 内嵌封面本就罕见，统一交给同目录图片回退更稳妥。
	static const std::array<const char*, 8> kEmbedded = {
		".mp3", ".flac", ".ogg", ".oga", ".opus", ".m4a", ".mp4", ".aac" };
	const bool embedded = std::any_of(kEmbedded.begin(), kEmbedded.end(),
		[&](const char* e) { return ext == e; });
	if (embedded)
	{
		try
		{
			bytes = embedded_picture(path);
		}
		catch (...)
		{
			// 单个坏文件不能中断后台扫描线程。
			bytes.clear();
		}
	}
	if (!bytes.empty())
		return bytes;
	try
	{
		return read_sidecar(path);
	}
	catch (...)
	{
		return {};
	}
}

bool decode_thumbnail(const std::vector<std::uint8_t>& encoded, int size,
	RgbaImage& out)
{
	out = {};
	if (encoded.empty() || size <= 0 || size > 2048 ||
		encoded.size() > 64u * 1024u * 1024u)
		return false;

	int w = 0, h = 0, channels = 0;
	unsigned char* rgb = stbi_load_from_memory(encoded.data(),
		static_cast<int>(encoded.size()), &w, &h, &channels, 4);
	if (!rgb || w <= 0 || h <= 0)
	{
		if (rgb)
			stbi_image_free(rgb);
		return false;
	}

	// 居中裁成正方形，专辑封面几乎都是方的，非方图也不会被拉伸变形。
	const int side = std::min(w, h);
	const int ox = (w - side) / 2;
	const int oy = (h - side) / 2;
	std::vector<std::uint8_t> crop(static_cast<std::size_t>(side) * side * 4);
	for (int y = 0; y < side; ++y)
	{
		std::copy_n(rgb + (static_cast<std::size_t>(y + oy) * w + ox) * 4,
			static_cast<std::size_t>(side) * 4,
			crop.data() + static_cast<std::size_t>(y) * side * 4);
	}
	stbi_image_free(rgb);

	std::vector<std::uint8_t> scaled(static_cast<std::size_t>(size) * size * 4);
	unsigned char* result = stbir_resize_uint8_linear(
		crop.data(), side, side, side * 4,
		scaled.data(), size, size, size * 4,
		STBIR_RGBA);
	if (!result)
		return false;

	out.width = size;
	out.height = size;
	out.pixels = std::move(scaled);
	return true;
}

bool load_rgba(const fs::path& path, RgbaImage& out)
{
	out = {};
	std::vector<std::uint8_t> encoded;
	if (!read_file(path, encoded))
		return false;
	int w = 0, h = 0, channels = 0;
	unsigned char* rgb = stbi_load_from_memory(encoded.data(),
		static_cast<int>(encoded.size()), &w, &h, &channels, 4);
	if (!rgb || w <= 0 || h <= 0)
	{
		if (rgb)
			stbi_image_free(rgb);
		return false;
	}
	out.width = w;
	out.height = h;
	out.pixels.assign(rgb, rgb + static_cast<std::size_t>(w) * h * 4);
	stbi_image_free(rgb);
	return !out.empty();
}

bool write_png(const fs::path& path, const RgbaImage& image)
{
	if (image.empty())
		return false;
	std::vector<std::uint8_t> encoded;
	encoded.reserve(image.pixels.size() / 2);
	if (!stbi_write_png_to_func(&png_write_callback, &encoded,
			image.width, image.height, 4, image.pixels.data(),
			image.width * 4))
		return false;
	return write_file(path, encoded.data(), encoded.size());
}

std::string CoverCache::ensure(const std::string& audio_utf8,
	std::uint64_t file_size, std::uint64_t mtime)
{
	if (root_.empty() || audio_utf8.empty())
		return {};
	const std::string key = make_key(audio_utf8, file_size, mtime);
	const fs::path png = root_ / key;
	const fs::path none = root_ / (key + ".none");
	std::error_code ec;

	if (fs::is_regular_file(png, ec) && !ec)
	{
		++reused_;
		return key;
	}
	if (fs::is_regular_file(none, ec) && !ec)
	{
		++missing_;
		return {};
	}

	fs::create_directories(root_, ec);
	if (ec)
		return {};

	const std::vector<std::uint8_t> encoded =
		extract_cover_bytes(path_from_utf8(audio_utf8));
	RgbaImage thumb;
	if (!decode_thumbnail(encoded, kThumbSize, thumb) ||
		!write_png(png, thumb))
	{
		// 无封面（或图片本身损坏）写哨兵，避免每次扫描重复解码标签。
		write_file(none, reinterpret_cast<const std::uint8_t*>("0"), 1);
		invalidate(key);
		++missing_;
		return {};
	}
	// 文件已重写：即使 key 相同也不能继续用旧的解码结果。
	invalidate(key);
	++generated_;
	return key;
}

bool CoverCache::has(std::string_view key) const
{
	if (!valid_key(key) || root_.empty())
		return false;
	std::error_code ec;
	return fs::is_regular_file(path_of(key), ec) && !ec;
}

fs::path CoverCache::path_of(std::string_view key) const
{
	if (!valid_key(key) || root_.empty())
		return {};
	return root_ / std::string(key);
}

RgbaImage CoverCache::load(std::string_view key) const
{
	RgbaImage img;
	if (!valid_key(key))
		return img;

	{
		std::lock_guard<std::mutex> lock(memory_mutex_);
		const auto it = memory_index_.find(std::string(key));
		if (it != memory_index_.end())
		{
			memory_lru_.splice(memory_lru_.begin(), memory_lru_, it->second);
			++memory_hits_;
			return it->second->second;
		}
		++memory_misses_;
	}

	if (!load_rgba(path_of(key), img))
		return img;

	std::lock_guard<std::mutex> lock(memory_mutex_);
	// 读盘期间另一个线程可能已经填过同一 key，再查一次避免重复条目。
	if (const auto it = memory_index_.find(std::string(key));
		it != memory_index_.end())
	{
		memory_lru_.splice(memory_lru_.begin(), memory_lru_, it->second);
		++memory_hits_;
		return it->second->second;
	}
	memory_lru_.emplace_front(std::string(key), img);
	memory_index_.emplace(std::string(key), memory_lru_.begin());
	while (memory_lru_.size() > kMaxMemoryImages)
	{
		const auto last = std::prev(memory_lru_.end());
		memory_index_.erase(last->first);
		memory_lru_.pop_back();
		++memory_evicted_;
	}
	return memory_lru_.front().second;
}

void CoverCache::invalidate(std::string_view key) const
{
	if (!valid_key(key))
		return;
	std::lock_guard<std::mutex> lock(memory_mutex_);
	const auto it = memory_index_.find(std::string(key));
	if (it == memory_index_.end())
		return;
	memory_lru_.erase(it->second);
	memory_index_.erase(it);
}

std::size_t CoverCache::memory_live() const
{
	std::lock_guard<std::mutex> lock(memory_mutex_);
	return memory_lru_.size();
}

std::size_t CoverCache::memory_evicted() const
{
	std::lock_guard<std::mutex> lock(memory_mutex_);
	return memory_evicted_;
}

std::size_t CoverCache::memory_hits() const
{
	std::lock_guard<std::mutex> lock(memory_mutex_);
	return memory_hits_;
}

std::size_t CoverCache::memory_misses() const
{
	std::lock_guard<std::mutex> lock(memory_mutex_);
	return memory_misses_;
}

} // namespace music::library
