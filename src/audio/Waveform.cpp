#include "Waveform.h"

#include "Decoder.h"

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>

namespace music::audio {
namespace {

constexpr std::uint64_t kBins = 1024;
constexpr std::uint64_t kBlock = 4096;
constexpr std::uint64_t kMaxFrames = 192'000'000;
constexpr std::uint64_t kMaxBytes = 1ull << 30;

bool within_duration_budget(double ms)
{
	return ms > 0.0 && ms <= 60.0 * 60.0 * 1000.0;
}

bool local_fixed_path(const std::filesystem::path& file, std::stop_token stop)
{
#if defined(_WIN32)
	// 先按盘符排除 UNC、网络映射盘和可移除盘，不为这些来源再打开一次。
	const auto root = file.root_path();
	const auto name = root.root_name().native();
	if (name.size() != 2 || name[1] != L':')
		return false;
	const UINT kind = GetDriveTypeW(root.c_str());
	if (kind != DRIVE_FIXED && kind != DRIVE_RAMDISK)
		return false;
	// 逐级检查，避免盘符看似本地，实际经目录联接/符号链接指向共享盘或离线文件。
	auto component_path = root;
	for (const auto& component : file.relative_path())
	{
		if (stop.stop_requested())
			return false;
		component_path /= component;
		const DWORD attrs = GetFileAttributesW(component_path.c_str());
		if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_OFFLINE)))
			return false;
	}
	return true;
#else
	return true;
#endif
}

} // namespace

Waveform build_waveform(const std::filesystem::path& path,
	double duration_ms, std::stop_token stop)
{
	if (stop.stop_requested() || !within_duration_budget(duration_ms))
		return {};

	const auto file = std::filesystem::absolute(path).make_preferred();
	std::error_code ec;
	if (!local_fixed_path(file, stop) || !std::filesystem::is_regular_file(file, ec) ||
		std::filesystem::file_size(file, ec) > kMaxBytes || stop.stop_requested())
		return {};
	Decoder decoder;
	if (!decoder.open_for_waveform(file, duration_ms, stop) || decoder.total_frames() == 0 ||
		std::abs(decoder.duration_ms() - duration_ms) > 0.5 ||
		decoder.total_frames() > kMaxFrames || decoder.channels() > 32)
		return {};

	const std::uint64_t total = decoder.total_frames();
	const std::uint64_t bins = std::min(kBins, total);
	Waveform peaks(static_cast<std::size_t>(bins));
	std::array<float, kBlock * 2> block{};
	std::uint64_t bin = 0;
	std::uint64_t bin_end = (total + bins - 1) / bins;
	for (std::uint64_t frame = 0; frame < total;)
	{
		if (stop.stop_requested())
			return {};
		const auto got = decoder.read_stereo(block.data(), kBlock);
		if (got == 0 || got > total - frame)
			return {}; // 解码与时长不一致时不发布部分或错位的波形。
		for (std::uint64_t i = 0; i < got;)
		{
			float& peak = peaks[static_cast<std::size_t>(bin)];
			const auto end = std::min(got, i + bin_end - frame);
			for (auto s = i * 2; s < end * 2; ++s)
			{
				const float sample = std::abs(block[static_cast<std::size_t>(s)]);
				if (sample > peak && std::isfinite(sample))
					peak = std::min(sample, 1.0f);
			}
			frame += end - i;
			i = end;
			if (frame == bin_end)
			{
				++bin;
				bin_end = ((bin + 1) * total + bins - 1) / bins;
			}
		}
	}
	if (stop.stop_requested() || decoder.read_stereo(block.data(), kBlock) != 0)
		return {};
	return peaks;
}

WaveformPreview::~WaveformPreview()
{
	cancel();
}

void WaveformPreview::cancel()
{
	stop_.request_stop();
	wanted_ = 0;
	attempted_ = false;
	peaks_.clear();
	++revision_;
}

void WaveformPreview::update(std::uint64_t playback_id, const std::string& path, double duration_ms)
{
	const auto wanted = !path.empty() && within_duration_budget(duration_ms) ? playback_id : 0;
	if (wanted != wanted_)
	{
		cancel();
		wanted_ = wanted;
	}

	try
	{
		if (task_.valid() && task_.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
		{
			auto result = task_.get();
			if (!stop_.stop_requested())
			{
				peaks_ = std::move(result);
				++revision_;
			}
		}
		if (!task_.valid() && wanted_ && !attempted_)
		{
			attempted_ = true;
			stop_ = std::stop_source{};
			task_ = std::async(std::launch::async, [path, duration_ms, stop = stop_.get_token()] {
				const auto utf8 = std::u8string_view(
					reinterpret_cast<const char8_t*>(path.data()), path.size());
				return build_waveform(std::filesystem::path(utf8), duration_ms, stop);
			});
		}
	}
	catch (const std::exception& e)
	{
		std::fprintf(stderr, "[waveform] %s\n", e.what());
	}
}

} // namespace music::audio
