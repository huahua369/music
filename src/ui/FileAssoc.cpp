#include "FileAssoc.h"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <ShlObj.h>

#include <string>
#include <vector>

#include "library/Track.h"

namespace music::ui {
namespace {

constexpr const wchar_t* kProgId = L"music.audio";
constexpr const wchar_t* kClassesKey = L"Software\\Classes";

std::wstring exe_path()
{
	std::vector<wchar_t> buf(1024);
	for (;;)
	{
		const DWORD n = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
		if (n == 0)
			return {};
		if (n < buf.size() - 1)
			return std::wstring(buf.data(), n);
		buf.resize(buf.size() * 2);
	}
}

bool set_default_value(const std::wstring& subkey, const std::wstring& value)
{
	HKEY key = nullptr;
	if (RegCreateKeyExW(HKEY_CURRENT_USER, subkey.c_str(), 0, nullptr,
		REG_OPTION_NON_VOLATILE, KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS)
		return false;
	const LONG rc = RegSetValueExW(key, nullptr, 0, REG_SZ,
		reinterpret_cast<const BYTE*>(value.c_str()),
		static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t)));
	RegCloseKey(key);
	return rc == ERROR_SUCCESS;
}

std::wstring read_default_value(const std::wstring& subkey)
{
	HKEY key = nullptr;
	if (RegOpenKeyExW(HKEY_CURRENT_USER, subkey.c_str(), 0, KEY_QUERY_VALUE, &key) != ERROR_SUCCESS)
		return {};
	std::vector<wchar_t> buf(1024);
	DWORD type = 0, bytes = static_cast<DWORD>(buf.size() * sizeof(wchar_t));
	const LONG rc = RegQueryValueExW(key, nullptr, nullptr, &type,
		reinterpret_cast<BYTE*>(buf.data()), &bytes);
	RegCloseKey(key);
	if (rc != ERROR_SUCCESS || type != REG_SZ)
		return {};
	return std::wstring(buf.data());
}

std::vector<std::wstring> extension_keys()
{
	std::vector<std::wstring> keys;
	for (const std::string& ext : library::supported_extensions())
	{
		std::wstring wide(ext.begin(), ext.end());
		keys.push_back(std::wstring(kClassesKey) + L"\\" + wide);
	}
	return keys;
}

void notify_assoc_changed()
{
	SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
}

} // namespace

bool file_association_enabled()
{
	const std::wstring progid = std::wstring(kClassesKey) + L"\\" + kProgId;
	if (read_default_value(progid + L"\\shell\\open\\command").empty())
		return false;
	return read_default_value(std::wstring(kClassesKey) + L"\\.mp3") == kProgId;
}

bool set_file_association(bool on)
{
	const std::wstring progid = std::wstring(kClassesKey) + L"\\" + kProgId;
	if (!on)
	{
		for (const std::wstring& key : extension_keys())
		{
			if (read_default_value(key) != kProgId)
				continue;   // 别人设定的关联不碰
			HKEY handle = nullptr;
			if (RegOpenKeyExW(HKEY_CURRENT_USER, key.c_str(), 0, KEY_SET_VALUE, &handle) == ERROR_SUCCESS)
			{
				RegDeleteValueW(handle, nullptr);
				RegCloseKey(handle);
			}
			RegDeleteKeyW(HKEY_CURRENT_USER, key.c_str());
		}
		RegDeleteTreeW(HKEY_CURRENT_USER, progid.c_str());
		notify_assoc_changed();
		return !file_association_enabled();
	}

	const std::wstring exe = exe_path();
	if (exe.empty())
		return false;
	const std::wstring quoted_exe = L"\"" + exe + L"\"";
	bool ok = set_default_value(progid, L"music 音频文件");
	ok = set_default_value(progid + L"\\DefaultIcon", quoted_exe + L",0") && ok;
	ok = set_default_value(progid + L"\\shell\\open\\command", quoted_exe + L" \"%1\"") && ok;
	for (const std::wstring& key : extension_keys())
		ok = set_default_value(key, kProgId) && ok;
	if (!ok)
	{
		set_file_association(false);
		return false;
	}
	notify_assoc_changed();
	return true;
}

} // namespace music::ui
#else
namespace music::ui {
bool file_association_enabled() { return false; }
bool set_file_association(bool) { return false; }
} // namespace music::ui
#endif
