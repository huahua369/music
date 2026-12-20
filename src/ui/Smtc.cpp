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
#include <deque>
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
	bool com_owned = false;   // 本类调用过 CoInitializeEx，析构时配对释放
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
	const bool com_owned = impl_->com_owned;
	delete impl_;
	if (com_owned)
		CoUninitialize();
}

bool SmtcBridge::init(void* hwnd)
{
	if (!hwnd || impl_)
		return false;

	// 主线程几乎必然已被 vgui 初始化为 STA（OLE 拖放 RegisterDragDrop 的
	// 硬要求）。不要用 winrt::init_apartment(MTA)——STA 线程上它会抛
	// RPC_E_CHANGED_MODE，调试器每次启动都停在 first-chance。改用
	// CoInitializeEx 按 STA 探测：已初始化 → S_FALSE，没有 → S_OK（两种都
	// 需要配对 CoUninitialize）；模式冲突（MTA）时不拥有也不报错。SMTC 是
	// agile 对象，STA 主线程调用它的同步 API 没有问题；按钮回调本来就在
	// 线程池线程触发。
	auto* impl = new Impl();
	const HRESULT com_hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
	if (SUCCEEDED(com_hr))
		impl->com_owned = true;
	else if (com_hr != RPC_E_CHANGED_MODE)
	{
		delete impl;
		return false;
	}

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
			// 封面引用用全同步的 CreateFromUri：SMTC 渲染时自行读取文件。
			// 千万不要走 DataWriter/StoreAsync().get()——主线程是 STA（vgui
			// 的 OLE 拖放要求），STA 上阻塞等待异步会直接抛 hresult_error。
			// 封面缓存路径是 %APPDATA% 下的纯 ASCII 哈希名，URI 无需转义。
			std::wstring p = winrt::to_hstring(cover_path).c_str();
			for (auto& c : p)
				if (c == L'\\')
					c = L'/';
			updater.Thumbnail(RandomAccessStreamReference::CreateFromUri(
				Uri(L"file:///" + p)));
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
