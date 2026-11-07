#include "ui/Smtc.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

// SMTC 的 WinRT 类型在本 SDK 布局里收在 Windows.Media.h 中；GetForWindow
// 走经典 COM interop（winrt 头不带窗口绑定入口）。
#include <SystemMediaTransportControlsInterop.h>

#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Media.h>
#include <winrt/Windows.Storage.Streams.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <deque>
#include <fstream>
#include <mutex>

#pragma comment(lib, "windowsapp.lib")

namespace music::ui {

using namespace winrt;
using namespace Windows::Foundation;
using namespace Windows::Media;
using namespace Windows::Storage::Streams;

struct SmtcBridge::Impl
{
	SystemMediaTransportControls smtc{ nullptr };
	SystemMediaTransportControls::ButtonPressed_revoker pressed{};
	std::mutex lock;
	std::deque<int> commands;
};

SmtcBridge::~SmtcBridge()
{
	if (!impl_)
		return;
	if (impl_->smtc)
	{
		impl_->pressed.revoke();
		try
		{
			impl_->smtc.DisplayUpdater().ClearAll();
			impl_->smtc.IsEnabled(false);
		}
		catch (...)
		{
		}
	}
	delete impl_;
}

bool SmtcBridge::init(void* hwnd)
{
	if (!hwnd || impl_)
		return false;

	// 主线程尚未初始化 COM：MTA 适合线程池回调 + 阻塞等待。失败（已初始
	// 化为 STA 等）也继续，让激活工厂自行决定。
	try
	{
		winrt::init_apartment(winrt::apartment_type::multi_threaded);
	}
	catch (...)
	{
	}

	auto* impl = new Impl();
	bool ok = false;
	try
	{
		auto interop = try_get_activation_factory<SystemMediaTransportControls,
			ISystemMediaTransportControlsInterop>();
		SystemMediaTransportControls smtc{ nullptr };
		const HRESULT hr = interop->GetForWindow(
			static_cast<HWND>(hwnd), guid_of<SystemMediaTransportControls>(),
			winrt::put_abi(smtc));
		if (SUCCEEDED(hr))
		{
			impl->smtc = std::move(smtc);
			impl->pressed = impl->smtc.ButtonPressed(auto_revoke,
				[impl](auto&&, SystemMediaTransportControlsButtonPressedEventArgs const& args)
				{
					int cmd = 0;
					switch (args.Button())
					{
					case SystemMediaTransportControlsButton::Play: cmd = 1; break;
					case SystemMediaTransportControlsButton::Pause: cmd = 2; break;
					case SystemMediaTransportControlsButton::Stop: cmd = 3; break;
					case SystemMediaTransportControlsButton::Next: cmd = 4; break;
					case SystemMediaTransportControlsButton::Previous: cmd = 5; break;
					default: return;
					}
					std::lock_guard<std::mutex> lk(impl->lock);
					impl->commands.push_back(cmd);
				});
			impl->smtc.IsEnabled(true);
			impl->smtc.PlaybackStatus(MediaPlaybackStatus::Stopped);
			ok = true;
		}
	}
	catch (...)
	{
		ok = false;
	}
	if (ok)
	{
		impl_ = impl;
		return true;
	}
	delete impl;
	return false;
}

void SmtcBridge::set_status(bool playing)
{
	if (!impl_ || !impl_->smtc)
		return;
	try
	{
		impl_->smtc.PlaybackStatus(playing ? MediaPlaybackStatus::Playing
			: MediaPlaybackStatus::Paused);
	}
	catch (...)
	{
	}
}

void SmtcBridge::set_track(const std::string& title, const std::string& artist,
	const std::string& album, const std::string& cover_path)
{
	if (!impl_ || !impl_->smtc)
		return;
	try
	{
		SystemMediaTransportControlsDisplayUpdater updater =
			impl_->smtc.DisplayUpdater();
		updater.Type(MediaPlaybackType::Music);
		auto music = updater.MusicProperties();
		music.Title(winrt::to_hstring(title));
		if (!artist.empty())
			music.Artist(winrt::to_hstring(artist));
		if (!album.empty())
			music.AlbumTitle(winrt::to_hstring(album));

		if (!cover_path.empty())
		{
			// 封面是本地 PNG 缓存文件：读进内存再包成随机访问流，避开
			// StorageFile 异步打开在主线程的 .get() 约束。
			std::ifstream f(std::filesystem::path(
				reinterpret_cast<const char8_t*>(cover_path.c_str())),
				std::ios::binary);
			if (f)
			{
				std::vector<std::uint8_t> bytes(
					(std::istreambuf_iterator<char>(f)),
					std::istreambuf_iterator<char>());
				if (!bytes.empty())
				{
					InMemoryRandomAccessStream stream;
					DataWriter writer(stream);
					writer.WriteBytes(winrt::array_view<const std::uint8_t>(
						bytes.data(), bytes.data() + bytes.size()));
					writer.StoreAsync().get();
					writer.FlushAsync().get();
					stream.Seek(0);
					updater.Thumbnail(RandomAccessStreamReference::CreateFromStream(stream));
				}
			}
		}
		updater.Update();
	}
	catch (...)
	{
		// 面板更新失败不影响播放（如封面读取失败）。
	}
}

void SmtcBridge::set_timeline(double position_s, double duration_s)
{
	if (!impl_ || !impl_->smtc)
		return;
	try
	{
		using namespace std::chrono;
		SystemMediaTransportControlsTimelineProperties t{};
		t.StartTime(seconds(0));
		t.EndTime(seconds(duration_s < 0 ? 0 : (long long)duration_s));
		t.Position(seconds(position_s < 0 ? 0 : (long long)position_s));
		t.MinSeekTime(seconds(0));
		t.MaxSeekTime(seconds(duration_s < 0 ? 0 : (long long)duration_s));
		impl_->smtc.UpdateTimelineProperties(t);
	}
	catch (...)
	{
	}
}

int SmtcBridge::pop_command()
{
	if (!impl_)
		return 0;
	std::lock_guard<std::mutex> lk(impl_->lock);
	if (impl_->commands.empty())
		return 0;
	const int cmd = impl_->commands.front();
	impl_->commands.pop_front();
	return cmd;
}

} // namespace music::ui
