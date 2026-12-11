// MIDI 的曲库元数据：与 audio/MidiFile 共用 SMF 解析，但绝不加载音色。
#include "library/MidiMetadata.h"

#include "audio/MidiFile.h"
#include "library/Track.h"

#include <chrono>
#include <cctype>
#include <ctime>
#include <string>
#include <string_view>

namespace music::library {
namespace fs = std::filesystem;
namespace {

std::string lower(std::string s)
{
	for (char& c : s)
		c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	return s;
}

std::string trim(std::string s)
{
	const std::size_t a = s.find_first_not_of(" \t\r\n");
	if (a == std::string::npos)
		return {};
	const std::size_t b = s.find_last_not_of(" \t\r\n");
	return s.substr(a, b - a + 1);
}

// 与其它格式一致：标签缺失时才用文件名补齐，不覆盖 SMF 里的真实标题。
void apply_filename_heuristics(Track& t, const fs::path& path)
{
	const std::string stem = path_to_utf8(path.stem());
	const std::string parent = path_to_utf8(path.parent_path().filename());

	if (t.title.empty())
	{
		constexpr std::string_view kSep = " - ";
		const auto pos = stem.find(kSep);
		if (pos != std::string::npos && pos > 0 && pos + kSep.size() < stem.size())
		{
			t.artist = trim(stem.substr(0, pos));
			t.title = trim(stem.substr(pos + kSep.size()));
		}
		else
		{
			t.title = trim(stem);
		}
	}
	if (t.album.empty())
		t.album = trim(parent);
}

} // namespace

Track read_midi_metadata(const fs::path& path)
{
	Track t;
	t.path = path_to_utf8(path);
	t.format = lower(path_to_utf8(path.extension()));
	t.sample_rate = music::audio::kMidiSampleRate;
	t.channels = 2;

	std::error_code ec;
	t.file_size = static_cast<std::uint64_t>(fs::file_size(path, ec));
	if (!ec)
	{
		const auto ftime = fs::last_write_time(path, ec);
		if (!ec)
		{
			const auto sys =
				std::chrono::clock_cast<std::chrono::system_clock>(ftime);
			t.mtime = static_cast<std::uint64_t>(
				std::chrono::system_clock::to_time_t(sys));
		}
	}
	t.added_at = static_cast<std::uint64_t>(std::time(nullptr));

	// 损坏的 MIDI 只留下 0 时长记录，扫描线程不中断。
	try
	{
		const auto sequence = music::audio::read_midi_file(path, false);
		t.title = sequence.title;
		t.duration_ms = music::audio::midi_duration_ms(sequence);
	}
	catch (...)
	{
	}

	apply_filename_heuristics(t, path);
	if (t.title.empty())
		t.title = path_to_utf8(path.filename());
	return t;
}

} // namespace music::library
