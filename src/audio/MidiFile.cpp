// 标准 MIDI 文件（SMF）解析：只做格式与时基换算，不依赖音源或第三方库。
// 解析结果同时供播放（事件流）与曲库扫描（标题/时长）使用。
#include "audio/MidiFile.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <fstream>
#include <limits>
#include <queue>
#include <span>
#include <utility>

namespace music::audio {
namespace fs = std::filesystem;

MidiError::MidiError(MidiErrorKind kind_, const char* message)
	: std::runtime_error(message)
	, kind(kind_)
{
}

namespace {

constexpr std::size_t kMaxBytes = 32u * 1024u * 1024u;
constexpr std::size_t kMaxTracks = 128;
constexpr std::size_t kMaxEvents = 1'000'000;   // 含被跳过的 Meta/SysEx
constexpr std::uint64_t kMaxFrames = 4ull * 60 * 60 * kMidiSampleRate;
constexpr std::uint32_t kMthd = 0x4d546864;     // MThd
constexpr std::uint32_t kMtrk = 0x4d54726b;     // MTrk

struct Reader {
	std::span<const std::uint8_t> remaining;

	bool empty() const { return remaining.empty(); }

	std::span<const std::uint8_t> take(std::size_t count)
	{
		if (count > remaining.size())
			throw MidiError(MidiErrorKind::malformed, "MIDI 数据被截断");
		const auto prefix = remaining.first(count);
		remaining = remaining.subspan(count);
		return prefix;
	}

	std::uint8_t byte() { return take(1).front(); }

	std::uint8_t data()
	{
		const auto value = byte();
		if (value >= 0x80)
			throw MidiError(MidiErrorKind::malformed, "MIDI 数据字节非法");
		return value;
	}

	std::uint32_t big_endian(std::size_t count)
	{
		std::uint32_t value = 0;
		for (const auto b : take(count))
			value = (value << 8) | b;
		return value;
	}

	std::uint32_t vlq()
	{
		std::uint32_t value = 0;
		for (int i = 0; i < 4; ++i)
		{
			const auto b = byte();
			value = (value << 7) | (b & 0x7fu);
			if (b < 0x80)
				return value;
		}
		throw MidiError(MidiErrorKind::malformed, "MIDI 变长数值超过四字节");
	}
};

struct Track {
	Reader input{};
	std::uint64_t tick = 0;
	std::uint8_t running_status = 0;
};

struct Pending {
	std::uint64_t tick = 0;
	std::size_t track = 0;
	std::uint8_t status = 0;
	std::uint8_t a = 0;
	std::uint8_t b = 0;
	std::uint32_t tempo = 0;    // status 0xff：正数 tempo，0 表示 EOT
	std::uint8_t meta = 0;      // status 0xff 的 Meta 类型
	std::span<const std::uint8_t> text{};   // 轨道名等文本 Meta 的原始字节
};

struct Later {
	bool operator()(const Pending& lhs, const Pending& rhs) const
	{
		return lhs.tick == rhs.tick ? lhs.track > rhs.track : lhs.tick > rhs.tick;
	}
};

Pending advance(Track& track, std::size_t index, std::size_t& event_count)
{
	auto& in = track.input;
	while (!in.empty())
	{
		if (event_count == kMaxEvents)
			throw MidiError(MidiErrorKind::limit, "MIDI 事件数超过上限");
		++event_count;
		track.tick += in.vlq();
		const auto first = in.byte();
		const auto status = first < 0x80 ? track.running_status : first;
		if (status >= 0x80 && status <= 0xef)
		{
			track.running_status = status;
			const auto a = first < 0x80 ? first : in.data();
			const auto family = status & 0xf0;
			const auto b = (family == 0xc0 || family == 0xd0) ? std::uint8_t{0} : in.data();
			return { track.tick, index, status, a, b };
		}

		// 运行状态只在轨道内有效，遇到 Meta/SysEx 即失效。
		track.running_status = 0;
		if (status == 0xf0 || status == 0xf7)
		{
			// 长度前缀的包直接跳过：GM System On / 厂商设置不重放，
			// 播放从 synth 默认状态开始。
			in.take(in.vlq());
		}
		else if (status == 0xff)
		{
			const auto type = in.data();
			const auto payload = in.take(in.vlq());
			if (type == 0x2f)
			{
				if (!payload.empty() || !in.empty())
					throw MidiError(MidiErrorKind::malformed, "MIDI End of Track 必须为空且在轨道末尾");
				return { track.tick, index, status };
			}
			if (type == 0x51)
			{
				Reader tempo_bytes{ payload };
				const auto tempo = tempo_bytes.big_endian(3);
				if (tempo == 0)
					throw MidiError(MidiErrorKind::malformed, "MIDI tempo 必须为正数");
				Pending pending{ track.tick, index, status };
				pending.tempo = tempo;
				pending.meta = type;
				return pending;
			}
			if (type == 0x03)
			{
				Pending pending{ track.tick, index, status };
				pending.meta = type;
				pending.text = payload;
				return pending;
			}
		}
		else
		{
			throw MidiError(MidiErrorKind::malformed, "MIDI 状态字节非法或缺少运行状态");
		}
	}
	throw MidiError(MidiErrorKind::malformed, "MIDI 轨道缺少 End of Track");
}

bool valid_utf8(std::span<const std::uint8_t> bytes)
{
	for (std::size_t i = 0; i < bytes.size();)
	{
		const auto lead = bytes[i];
		if (lead < 0x80)
		{
			++i;
			continue;
		}
		std::size_t extra = 0;
		std::uint32_t code = 0;
		if ((lead & 0xe0) == 0xc0) { extra = 1; code = lead & 0x1fu; }
		else if ((lead & 0xf0) == 0xe0) { extra = 2; code = lead & 0x0fu; }
		else if ((lead & 0xf8) == 0xf0) { extra = 3; code = lead & 0x07u; }
		else return false;
		if (i + extra >= bytes.size())
			return false;
		for (std::size_t k = 1; k <= extra; ++k)
		{
			const auto next = bytes[i + k];
			if ((next & 0xc0) != 0x80)
				return false;
			code = (code << 6) | (next & 0x3fu);
		}
		if ((extra == 1 && code < 0x80) || (extra == 2 && code < 0x800) ||
			(extra == 3 && code < 0x10000) || code > 0x10ffff ||
			(code >= 0xd800 && code <= 0xdfff))
			return false;
		i += extra + 1;
	}
	return true;
}

// SMF 的文本 Meta 没有声明编码：先按 UTF-8 接受，失败再按 Latin-1 转码
// （覆盖西欧标签；Shift-JIS/GBK 需要更强的检测，暂不支持）。
std::string decode_text(std::span<const std::uint8_t> bytes)
{
	while (!bytes.empty() && (bytes.front() == 0 || bytes.front() == ' '))
		bytes = bytes.subspan(1);
	while (!bytes.empty() &&
		(bytes.back() == 0 || bytes.back() == ' ' || bytes.back() == '\r' || bytes.back() == '\n'))
		bytes = bytes.first(bytes.size() - 1);
	if (bytes.empty())
		return {};

	if (valid_utf8(bytes))
		return std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size());

	std::string text;
	text.reserve(bytes.size() * 2);
	for (const auto b : bytes)
	{
		if (b < 0x80)
		{
			text.push_back(static_cast<char>(b));
		}
		else
		{
			text.push_back(static_cast<char>(0xc0 | (b >> 6)));
			text.push_back(static_cast<char>(0x80 | (b & 0x3f)));
		}
	}
	return text;
}

MidiSequence parse(std::span<const std::uint8_t> bytes, bool collect_events)
{
	if (bytes.size() > kMaxBytes)
		throw MidiError(MidiErrorKind::limit, "MIDI 文件超过 32 MiB 上限");

	Reader input{ bytes };
	const auto tag = input.big_endian(4);
	if (tag != kMthd)
	{
		if (tag == 0x52494646 && bytes.size() >= 12) // RIFF
		{
			input.take(4);
			if (input.big_endian(4) == 0x524d4944) // RMID
				throw MidiError(MidiErrorKind::unsupported, "不支持 RIFF RMID 封装");
		}
		throw MidiError(MidiErrorKind::malformed, "缺少 MIDI MThd 头");
	}

	Reader header{ input.take(input.big_endian(4)) };
	const auto format = header.big_endian(2);
	const auto track_count = header.big_endian(2);
	const auto division = header.big_endian(2);
	if (format > 1)
		throw MidiError(MidiErrorKind::unsupported, "只支持 MIDI 格式 0/1");
	if (track_count > kMaxTracks)
		throw MidiError(MidiErrorKind::limit, "MIDI 轨道数超过上限");
	if (track_count == 0 || (format == 0 && track_count != 1))
		throw MidiError(MidiErrorKind::malformed, "MIDI 轨道数与格式不匹配");
	if ((division & 0x8000) != 0)
		throw MidiError(MidiErrorKind::unsupported, "不支持 MIDI SMPTE 时基");
	if (division == 0)
		throw MidiError(MidiErrorKind::malformed, "MIDI PPQN 必须为正数");

	std::array<Track, kMaxTracks> tracks{};
	std::size_t loaded = 0;
	while (!input.empty())
	{
		const auto id = input.big_endian(4);
		const auto chunk = input.take(input.big_endian(4));
		if (id == kMtrk)
		{
			if (loaded == kMaxTracks)
				throw MidiError(MidiErrorKind::limit, "MIDI 轨道数超过上限");
			if (loaded == track_count)
				throw MidiError(MidiErrorKind::malformed, "MIDI 轨道数多于声明值");
			tracks[loaded++].input = Reader{ chunk };
		}
		else if (id == kMthd)
		{
			throw MidiError(MidiErrorKind::malformed, "MIDI 出现重复的 MThd 头");
		}
		// 其它 chunk 按 RP-001 允许，长度已校验。
	}
	if (loaded != track_count)
		throw MidiError(MidiErrorKind::malformed, "MIDI 轨道数少于声明值");

	// 每条轨道只保留一个前瞻事件，堆按 tick、轨道号排序。
	std::priority_queue<Pending, std::vector<Pending>, Later> pending;
	std::size_t event_count = 0;
	for (std::size_t i = 0; i < loaded; ++i)
		pending.push(advance(tracks[i], i, event_count));

	MidiSequence sequence;
	sequence.format = static_cast<std::uint16_t>(format);
	sequence.division = static_cast<std::uint16_t>(division);
	std::uint64_t tick = 0;
	std::uint32_t tempo = 500'000;
	// 48 kHz 下 frames = delta_ticks * us_per_quarter * 6 / (PPQN * 125)。
	// 保留未取整的分子跨 tempo 变化；乘法前先按预算检查，避免溢出。
	static_assert(kMidiSampleRate * 125 == 1'000'000 * 6);
	static_assert(kMaxFrames < (std::numeric_limits<std::uint64_t>::max)() / (0x7fff * 125));
	const std::uint64_t denominator = std::uint64_t{ division } * 125;
	const std::uint64_t budget = kMaxFrames * denominator;
	std::uint64_t numerator = 0;
	bool title_from_track0 = false;
	while (!pending.empty())
	{
		const auto event = pending.top();
		pending.pop();
		const auto delta = event.tick - tick;
		const auto scale = std::uint64_t{ tempo } * 6;
		if (delta > (budget - numerator) / scale)
			throw MidiError(MidiErrorKind::limit, "MIDI 时长超过四小时");
		numerator += delta * scale;
		tick = event.tick;
		const auto frame = (numerator + denominator / 2) / denominator; // 四舍五入

		if (event.status != 0xff)
		{
			if (collect_events)
				sequence.events.push_back({ frame, event.status, event.a, event.b });
		}
		else if (event.tempo != 0)
		{
			// 格式 1 约定 tempo 在轨道 0；其它轨道的 tempo 也按同一确定顺序接受。
			tempo = event.tempo;
		}
		else if (event.meta == 0x03)
		{
			const std::string text = decode_text(event.text);
			// 轨道 0 的名字优先；之前从其它轨道拿到的名字会被它覆盖。
			if (!text.empty() && !title_from_track0 &&
				(event.track == 0 || sequence.title.empty()))
			{
				sequence.title = text;
				if (event.track == 0)
					title_from_track0 = true;
			}
		}
		else
		{
			// 较晚的 End of Track 生效，最后一轨的静音尾巴也算进时长。
			sequence.end_frame = frame;
			continue;
		}
		pending.push(advance(tracks[event.track], event.track, event_count));
	}
	return sequence;
}

} // namespace

MidiSequence read_midi_file(const fs::path& path, bool collect_events)
{
	std::ifstream input(path, std::ios::binary | std::ios::ate);
	const std::streamoff size = input.tellg();
	if (size < 0)
		throw MidiError(MidiErrorKind::malformed, "无法打开或读取 MIDI 文件");
	if (size > static_cast<std::streamoff>(kMaxBytes))
		throw MidiError(MidiErrorKind::limit, "MIDI 文件超过 32 MiB 上限");
	if (!input.seekg(0))
		throw MidiError(MidiErrorKind::malformed, "MIDI 文件无法定位");
	std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size));
	if (!bytes.empty() &&
		!input.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(size)))
		throw MidiError(MidiErrorKind::malformed, "无法完整读取 MIDI 文件");
	if (input.peek() != std::char_traits<char>::eof() || input.bad())
		throw MidiError(MidiErrorKind::malformed, "MIDI 文件在读取期间发生变化");
	return parse(bytes, collect_events);
}

} // namespace music::audio
