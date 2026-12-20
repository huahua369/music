#include "library/MetadataReader.h"

#include <taglib/audioproperties.h>
#include <taglib/fileref.h>
#include <taglib/tag.h>
#include <taglib/tpropertymap.h>
#include <taglib/tstring.h>
#include <taglib/tstringlist.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <ctime>

#include "audio/Decoder.h"
#include "library/Track.h"

namespace music::library {
namespace fs = std::filesystem;

namespace {

std::string to_lower(std::string s)
{
	for (char& c : s)
		c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	return s;
}

std::string trim(std::string s)
{
	const std::size_t a = s.find_first_not_of(" \t\r\n");
	if (a == std::string::npos)
		return "";
	const std::size_t b = s.find_last_not_of(" \t\r\n");
	return s.substr(a, b - a + 1);
}

// 在字符串里找 4 位年份（19xx / 20xx），找不到返回 0。
int find_year(const std::string& s)
{
	for (std::size_t i = 0; i + 4 <= s.size(); ++i)
	{
		if (std::isdigit(static_cast<unsigned char>(s[i])) &&
			std::isdigit(static_cast<unsigned char>(s[i + 1])) &&
			std::isdigit(static_cast<unsigned char>(s[i + 2])) &&
			std::isdigit(static_cast<unsigned char>(s[i + 3])))
		{
			const int y = std::atoi(s.substr(i, 4).c_str());
			if (y >= 1900 && y <= 2099)
				return y;
		}
	}
	return 0;
}

// 解析 "3/12"、"1" 这类标签值的前导整数。
int leading_number(const std::string& s)
{
	const char* cs = s.c_str();
	char* end = nullptr;
	const long n = std::strtol(cs, &end, 10);
	if (end == cs || n <= 0 || n > 9999)
		return 0;
	return static_cast<int>(n);
}

std::string tag_text(const TagLib::String& s)
{
	return trim(s.to8Bit(true));
}

// 从 PropertyMap 取多值字段（ALBUMARTIST / DISCNUMBER 等不在通用 Tag 接口里）。
std::string property_text(const TagLib::PropertyMap& props, const char* key)
{
	const auto it = props.find(key);
	if (it == props.end())
		return {};
	return tag_text(it->second.toString("; "));
}

// 文件名启发式：只补 TagLib 没有提供的字段，绝不覆盖真实标签。
void apply_filename_heuristics(Track& t, const fs::path& path)
{
	const std::string stem = path_to_utf8(path.stem());
	const std::string parent = path_to_utf8(path.parent_path().filename());

	if (t.title.empty())
	{
		const std::string sep = " - ";
		const auto pos = stem.find(sep);
		if (pos != std::string::npos && pos > 0 && pos + sep.size() < stem.size())
		{
			if (t.artist.empty())
				t.artist = trim(stem.substr(0, pos));
			t.title = trim(stem.substr(pos + sep.size()));
		}
		else
		{
			t.title = trim(stem);
		}

		// 前导曲号：形如 "01 " / "01 - " / "01."
		if (!t.title.empty() && t.track_no == 0)
		{
			const char* cs = t.title.c_str();
			char* end = nullptr;
			const long n = std::strtol(cs, &end, 10);
			if (end != cs && n > 0 && n < 1000)
			{
				const char after = *end;
				if (after == ' ' || after == '-' || after == '.' || after == '\0')
				{
					t.track_no = static_cast<int>(n);
					std::string rest = trim(std::string(end + (after == '\0' ? 0 : 1)));
					if (!rest.empty())
						t.title = rest;
				}
			}
		}
	}

	if (t.album.empty())
		t.album = trim(parent);
	if (t.year == 0)
	{
		if (int y = find_year(stem))
			t.year = y;
		else if (int y2 = find_year(parent))
			t.year = y2;
	}
}

// TagLib 读取真实标签 + 音频属性。返回是否成功拿到标签对象。
bool read_tags(const fs::path& path, Track& t)
{
	// MSVC 下 path.c_str() 是 const wchar_t*，TagLib 的 FileName 有对应重载，
	// 中文路径不会经过本地代码页；其他平台是 const char*，同样直接可用。
	TagLib::FileRef ref(path.c_str());
	if (ref.isNull() || !ref.file() || !ref.tag())
		return false;

	const TagLib::Tag* tag = ref.tag();
	t.title = tag_text(tag->title());
	t.artist = tag_text(tag->artist());
	t.album = tag_text(tag->album());
	t.genre = tag_text(tag->genre());
	t.year = static_cast<int>(tag->year());
	t.track_no = static_cast<int>(tag->track());

	const TagLib::PropertyMap props = ref.file()->properties();
	t.album_artist = property_text(props, "ALBUMARTIST");
	if (t.track_no == 0)
		t.track_no = leading_number(property_text(props, "TRACKNUMBER"));
	t.disc_no = leading_number(property_text(props, "DISCNUMBER"));
	if (t.year == 0)
		t.year = leading_number(property_text(props, "DATE"));

	if (const TagLib::AudioProperties* audio = ref.audioProperties())
	{
		t.duration_ms = static_cast<double>(audio->lengthInMilliseconds());
		t.sample_rate = audio->sampleRate();
		t.channels = audio->channels();
		t.bitrate = audio->bitrate(); // kbps
	}

	// ReplayGain（P1）：RG 值走通用 PropertyMap（FLAC/OGG 的 Vorbis
	// comment、MP3 的 TXXX、MP4 freeform 都映射到这里），值形如
	// "+2.31 dB"。complexProperties 对这些文本键不生效，勿改回。
	// rg_checked 无条件置真——「扫过但标签缺失」与「还没扫」要能区分，
	// 增量扫描的复用判据依赖它。
	t.rg_checked = true;
	{
		const std::string rg = property_text(props, "REPLAYGAIN_TRACK_GAIN");
		if (!rg.empty())
		{
			try
			{
				t.rg_track_gain = std::stof(rg);
			}
			catch (...)
			{
			}
		}
	}
	return true;
}

} // namespace

Track read_metadata(const fs::path& path)
{
	Track t;
	t.path = path_to_utf8(path);
	t.format = to_lower(path_to_utf8(path.extension()));

	std::error_code ec;
	t.file_size = static_cast<std::uint64_t>(fs::file_size(path, ec));
	if (!ec)
	{
		auto ftime = fs::last_write_time(path, ec);
		if (!ec)
		{
			const auto sys =
				std::chrono::clock_cast<std::chrono::system_clock>(ftime);
			t.mtime = static_cast<std::uint64_t>(
				std::chrono::system_clock::to_time_t(sys));
		}
	}
	t.added_at = static_cast<std::uint64_t>(std::time(nullptr));

	// 单个损坏文件不应让后台扫描线程终止；标签失败时退回文件名启发式。
	try
	{
		read_tags(path, t);
	}
	catch (...)
	{
	}

	apply_filename_heuristics(t, path);

	// TagLib 对部分格式只给整秒时长、或拿不到采样率；缺什么就用解码器补齐。
	if (t.duration_ms <= 0.0 || t.sample_rate <= 0 || t.channels <= 0)
	{
		music::audio::Decoder dec;
		if (dec.open(path, nullptr))
		{
			if (t.duration_ms <= 0.0)
				t.duration_ms = dec.duration_ms();
			if (t.sample_rate <= 0)
				t.sample_rate = dec.sample_rate();
			if (t.channels <= 0)
				t.channels = dec.channels();
			dec.close();
		}
	}

	if (t.title.empty())
		t.title = path_to_utf8(path.filename());
	return t;
}

bool write_tags(const fs::path& path, const Track& tags, std::string* error)
{
	auto fail = [error](const char* message)
	{
		if (error)
			*error = message;
		return false;
	};
	try
	{
		TagLib::FileRef ref(path.c_str());
		if (ref.isNull() || !ref.file() || !ref.tag())
			return fail("无法打开标签（该格式可能不支持写回）");
		TagLib::Tag* tag = ref.tag();
		const auto str = [](const std::string& s) {
			return TagLib::String(s, TagLib::String::UTF8);
		};
		tag->setTitle(str(tags.title));
		tag->setArtist(str(tags.artist));
		tag->setAlbum(str(tags.album));
		tag->setGenre(str(tags.genre));
		tag->setYear(tags.year > 0 ? static_cast<unsigned int>(tags.year) : 0);
		tag->setTrack(tags.track_no > 0 ? static_cast<unsigned int>(tags.track_no) : 0);
		TagLib::PropertyMap props = ref.file()->properties();
		if (tags.album_artist.empty())
			props.erase("ALBUMARTIST");
		else
			props["ALBUMARTIST"] = TagLib::StringList(str(tags.album_artist));
		if (tags.disc_no > 0)
			props["DISCNUMBER"] = TagLib::StringList(str(std::to_string(tags.disc_no)));
		else
			props.erase("DISCNUMBER");
		ref.file()->setProperties(props);
		if (!ref.file()->save())
			return fail("写入标签失败（文件可能只读或正在被其它程序占用）");
		return true;
	}
	catch (...)
	{
		return fail("写入标签失败");
	}
}

bool write_cover(const fs::path& path, const std::vector<std::uint8_t>& image_bytes,
	const std::string& mime_type, std::string* error)
{
	auto fail = [error](const char* message)
	{
		if (error)
			*error = message;
		return false;
	};
	try
	{
		TagLib::FileRef ref(path.c_str());
		if (ref.isNull() || !ref.file())
			return fail("无法打开文件（该格式可能不支持写回）");
		const TagLib::String key("PICTURE", TagLib::String::UTF8);
		if (image_bytes.empty())
		{
			TagLib::List<TagLib::VariantMap> empty;
			if (!ref.file()->setComplexProperties(key, empty))
				return fail("移除封面失败（该格式可能不支持）");
		}
		else
		{
			TagLib::VariantMap pic;
			pic["pictureType"] = TagLib::String("Front Cover", TagLib::String::UTF8);
			pic["mimeType"] = TagLib::String(mime_type, TagLib::String::UTF8);
			pic["description"] = TagLib::String("", TagLib::String::UTF8);
			pic["data"] = TagLib::ByteVector(
				reinterpret_cast<const char*>(image_bytes.data()),
				static_cast<unsigned int>(image_bytes.size()));
			TagLib::List<TagLib::VariantMap> list;
			list.append(pic);
			if (!ref.file()->setComplexProperties(key, list))
				return fail("写入封面失败（该格式可能不支持）");
		}
		if (!ref.file()->save())
			return fail("写入封面失败（文件可能只读或正在被其它程序占用）");
		return true;
	}
	catch (...)
	{
		return fail("写入封面失败");
	}
}

} // namespace music::library
