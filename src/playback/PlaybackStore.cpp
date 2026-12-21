#include "playback/PlaybackStore.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <string_view>
#include <utility>

#include <nlohmann/json.hpp>
#include <SDL3/SDL.h>

#include "storage/StagedJsonBackup.h"

namespace music::playback {
namespace fs = std::filesystem;
using json = nlohmann::json;

namespace {

constexpr int kSchemaVersion = 1;
constexpr const char* kFavoriteName = "我喜欢的音乐";

// Windows 上 fs::path(std::string) 会按本地代码页（GBK）解释字节；项目内
// 所有路径字符串都是 UTF-8，必须显式经 u8string 往返。
fs::path from_utf8(std::string_view s)
{
	if (s.empty())
		return {};
	return fs::path(std::u8string(
		reinterpret_cast<const char8_t*>(s.data()), s.size()));
}

std::string to_utf8(const fs::path& p)
{
	const std::u8string u = p.u8string();
	if (u.empty())
		return {};
	return std::string(reinterpret_cast<const char*>(u.data()), u.size());
}

// 字段缺失或类型不符都回退默认值，坏文件不应让启动崩溃。
template <class T>
T get_or(const json& o, const char* key, T fallback)
{
	try
	{
		if (!o.is_object())
			return fallback;
		const auto it = o.find(key);
		if (it == o.end())
			return fallback;
		return it->get<T>();
	}
	catch (...)
	{
		return fallback;
	}
}

bool read_json_file(const fs::path& path, json& out)
{
	std::error_code ec;
	if (!fs::exists(path, ec) || ec)
		return false;
	std::ifstream f(path, std::ios::binary);
	if (!f)
		return false;
	try
	{
		f >> out;
		// 流提取只消费首个 JSON 值。后面只能有 JSON 空白，不能把
		// 带尾随垃圾（包括 NUL）的文件作为有效主配置。
		for (char ch; f.get(ch);)
			if (ch != ' ' && ch != '\t' && ch != '\r' && ch != '\n')
				return false;
	}
	catch (...)
	{
		return false;
	}
	return f.eof() && !f.bad() && out.is_object();
}

bool is_future_playback(const json& data)
{
	const auto version = data.find("schema_version");
	if (version == data.end() || !version->is_number_integer())
		return false;
	return version->is_number_unsigned()
		? version->get<std::uint64_t>() > kSchemaVersion
		: version->get<std::int64_t>() > kSchemaVersion;
}

using storage::BackupCandidate;

BackupCandidate read_backup_candidate(const fs::path& path)
{
	json data;
	if (!read_json_file(path, data))
		return BackupCandidate::Unusable;
	if (is_future_playback(data))
		return BackupCandidate::Future;
	const auto version = data.find("schema_version");
	if (version != data.end() &&
		(!version->is_number_integer() || (*version != 0 && *version != kSchemaVersion)))
		return BackupCandidate::Unusable;
	const auto playlists = data.find("playlists");
	const auto history = data.find("history");
	const auto session = data.find("session");
	return (playlists == data.end() || playlists->is_array()) &&
		(history == data.end() || history->is_array()) &&
		(session == data.end() || session->is_object())
		? BackupCandidate::Valid : BackupCandidate::Unusable;
}

json playlist_to_json(const Playlist& p)
{
	json o;
	o["id"] = p.id;
	o["name"] = p.name;
	o["favorite"] = p.favorite ? 1 : 0;
	o["created_at"] = p.created_at;
	o["tracks"] = p.paths;
	if (p.smart)
	{
		o["smart"] = 1;
		o["smart_kind"] = p.smart_kind;
		o["smart_text"] = p.smart_text;
		o["smart_number"] = p.smart_number;
	}
	return o;
}

Playlist playlist_from_json(const json& o)
{
	Playlist p;
	p.id = get_or<std::uint64_t>(o, "id", 0);
	p.name = get_or<std::string>(o, "name", {});
	p.favorite = get_or<int>(o, "favorite", 0) != 0;
	p.created_at = get_or<std::uint64_t>(o, "created_at", 0);
	p.smart = get_or<int>(o, "smart", 0) != 0;
	p.smart_kind = std::clamp(get_or<int>(o, "smart_kind", 0), 0, 4);
	p.smart_text = get_or<std::string>(o, "smart_text", {});
	p.smart_number = std::max(0, get_or<int>(o, "smart_number", 0));
	if (const auto it = o.find("tracks"); it != o.end() && it->is_array())
		for (const auto& t : *it)
			if (t.is_string())
			{
				const std::string path = t.get<std::string>();
				if (!path.empty() &&
					std::find(p.paths.begin(), p.paths.end(), path) == p.paths.end())
					p.paths.push_back(path);
			}
	return p;
}

json history_to_json(const HistoryEntry& h)
{
	json o;
	o["path"] = h.path;
	o["title"] = h.title;
	o["played_at"] = h.played_at;
	o["play_count"] = h.play_count;
	return o;
}

HistoryEntry history_from_json(const json& o)
{
	HistoryEntry h;
	h.path = get_or<std::string>(o, "path", {});
	h.title = get_or<std::string>(o, "title", {});
	h.played_at = get_or<std::uint64_t>(o, "played_at", 0);
	h.play_count = get_or<int>(o, "play_count", 0);
	return h;
}

std::string trim(std::string s)
{
	const auto first = s.find_first_not_of(" \t\r\n");
	if (first == std::string::npos)
		return {};
	const auto last = s.find_last_not_of(" \t\r\n");
	return s.substr(first, last - first + 1);
}

} // namespace

fs::path PlaybackStore::default_storage_path()
{
	if (const char* base = SDL_GetBasePath())
	{
		const fs::path exe_dir = from_utf8(std::string_view(base));
		std::error_code ec;
		if (fs::exists(exe_dir / "portable.flag", ec))
			return exe_dir / "data" / "playback.json";
	}
	if (char* pref = SDL_GetPrefPath("music", "MusicPlayer"))
	{
		const fs::path dir = from_utf8(std::string_view(pref));
		SDL_free(pref);
		return dir / "playback.json";
	}
	return fs::path("playback.json");
}

fs::path PlaybackStore::resolve_path() const
{
	return storage_path_.empty() ? default_storage_path() : storage_path_;
}

void PlaybackStore::set_storage_path(fs::path p)
{
	storage_path_ = std::move(p);
}

void PlaybackStore::ensure_favorite()
{
	for (const auto& p : playlists_)
		if (p.favorite)
			return;
	Playlist fav;
	fav.id = next_id_++;
	fav.name = kFavoriteName;
	fav.favorite = true;
	fav.created_at = static_cast<std::uint64_t>(std::time(nullptr));
	playlists_.insert(playlists_.begin(), std::move(fav));
}

bool PlaybackStore::load()
{
	storage_path_ = resolve_path();
	json j;
	const fs::path bak = fs::path(storage_path_.u8string() + u8".bak");
	const bool primary_read = read_json_file(storage_path_, j);
	bool ok = primary_read || read_json_file(bak, j);

	playlists_.clear();
	history_.clear();
	session_ = SessionState{};
	next_id_ = 1;

	if (ok)
	{
		try
		{
			if (!is_future_playback(j) && get_or<int>(j, "schema_version", 0) <= kSchemaVersion)
			{
				if (const auto it = j.find("playlists");
					it != j.end() && it->is_array())
				{
					for (const auto& o : *it)
					{
						Playlist p = playlist_from_json(o);
						if (p.id == 0 || p.name.empty())
							continue;
						next_id_ = std::max(next_id_, p.id + 1);
						playlists_.push_back(std::move(p));
					}
				}
				if (const auto it = j.find("history");
					it != j.end() && it->is_array())
				{
					for (const auto& o : *it)
					{
						HistoryEntry h = history_from_json(o);
						if (h.path.empty())
							continue;
						// 历史按「最近播放」顺序存，加载时保持原顺序并去重。
						if (std::find_if(history_.begin(), history_.end(),
								[&](const HistoryEntry& x) { return x.path == h.path; })
							== history_.end())
							history_.push_back(std::move(h));
					}
				}
			if (const auto it = j.find("session");
				it != j.end() && it->is_object())
			{
				const json& s = *it;
				if (const auto q = s.find("queue"); q != s.end() && q->is_array())
					for (const auto& p : *q)
						if (p.is_string())
							session_.queue.push_back(p.get<std::string>());
				session_.current_index = get_or<std::int64_t>(s, "current_index", -1);
				session_.position_ms = get_or<double>(s, "position_ms", 0.0);
				session_.page = std::clamp(get_or<int>(s, "page", 0), 0, 8);
				session_.lyrics_offset_ms =
					std::clamp(get_or<int>(s, "lyrics_offset_ms", 0), -5000, 5000);
				session_.volume = get_or<float>(s, "volume", 0.8f);
				session_.shuffle = get_or<int>(s, "shuffle", 0) != 0;
				session_.repeat = repeat_from_int(get_or<int>(s, "repeat", 0));
				session_.muted = get_or<int>(s, "muted", 0) != 0;
				// 窗口状态记忆（M6）：旧文件没有这些键时保持哨兵默认值。
				session_.win_x = get_or<std::int32_t>(s, "win_x", -32000);
				session_.win_y = get_or<std::int32_t>(s, "win_y", -32000);
				session_.win_w = get_or<std::int32_t>(s, "win_w", 0);
				session_.win_h = get_or<std::int32_t>(s, "win_h", 0);
				session_.win_maximized = get_or<int>(s, "win_maximized", 0) != 0;
				// 桌面歌词：旧文件没有这些键时保持「关闭 + 锁定 + 未记录位置」。
				session_.desktop_lyrics =
					get_or<int>(s, "desktop_lyrics", 0) != 0;
				session_.desktop_lyrics_locked =
					get_or<int>(s, "desktop_lyrics_locked", 1) != 0;
				session_.desktop_lyrics_x =
					get_or<std::int32_t>(s, "desktop_lyrics_x", -32000);
				session_.desktop_lyrics_y =
					get_or<std::int32_t>(s, "desktop_lyrics_y", -32000);
				session_.mini_x = get_or<std::int32_t>(s, "mini_x", -32000);
				session_.mini_y = get_or<std::int32_t>(s, "mini_y", -32000);
				// 桌面歌词外观：旧文件没有这些键时保持「跟随主题 +
				// 默认独立色 + 白色未播放文字」。颜色按 0xAARRGGBB 存。
				session_.desktop_lyrics_follow_theme =
					get_or<int>(s, "desktop_lyrics_follow_theme", 1) != 0;
				session_.desktop_lyrics_color = static_cast<std::uint32_t>(
					get_or<std::int64_t>(s, "desktop_lyrics_color",
						0xFF4C8DFFLL));
				// 描边色的旧键名是 glow（外发光），保留读取以兼容上一版。
				if (s.find("desktop_lyrics_stroke_color") != s.end())
					session_.desktop_lyrics_stroke_color =
						static_cast<std::uint32_t>(get_or<std::int64_t>(s,
							"desktop_lyrics_stroke_color", 0xFF7FB8FFLL));
				else
					session_.desktop_lyrics_stroke_color =
						static_cast<std::uint32_t>(get_or<std::int64_t>(s,
							"desktop_lyrics_glow_color", 0xFF7FB8FFLL));
				session_.desktop_lyrics_stroke_width = std::clamp(
					get_or<float>(s, "desktop_lyrics_stroke_width", 1.6f),
					0.0f, 4.0f);
				session_.desktop_lyrics_shadow_color =
					static_cast<std::uint32_t>(get_or<std::int64_t>(s,
						"desktop_lyrics_shadow_color", 0x9E000000LL));
				session_.desktop_lyrics_shadow_x = std::clamp(
					get_or<float>(s, "desktop_lyrics_shadow_x", 1.6f),
					-6.0f, 6.0f);
				session_.desktop_lyrics_shadow_y = std::clamp(
					get_or<float>(s, "desktop_lyrics_shadow_y", 1.6f),
					-6.0f, 6.0f);
				session_.desktop_lyrics_base_color =
					static_cast<std::uint32_t>(get_or<std::int64_t>(s,
						"desktop_lyrics_base_color", 0xFFFFFFFFLL));
			}
			// 配色主题：顶层 "theme"（旧文件缺键 → 0 暗色）。
	theme_index_ = get_or<int>(j, "theme", 0);
	{
		const std::string lang = get_or<std::string>(j, "language", "zh");
		language_ = (lang == "en") ? "en" : "zh";
	}
	reduce_animations_ = get_or<int>(j, "reduce_animations", 0) != 0;
	song_sort_mode_ = std::clamp(get_or<int>(j, "song_sort_mode", 0), 0, 6);
	playback_speed_pct_ = std::clamp(get_or<int>(j, "playback_speed_pct", 100), 50, 200);
	rg_enabled_ = get_or<int>(j, "rg_enabled", 0) != 0;
	minimize_to_tray_ = get_or<int>(j, "minimize_to_tray", 0) != 0;
	spectrum_centered_ = get_or<int>(j, "spectrum_centered", 0) != 0;
	spectrum_flow_ = get_or<int>(j, "spectrum_flow", 0) != 0;
	gpu_prefer_low_power_ = get_or<int>(j, "gpu_prefer_low_power", 0) != 0;
	output_device_name_ = get_or<std::string>(j, "output_device_name", "");
	if (const auto it = j.find("hotkeys"); it != j.end() && it->is_array())
	{
		for (std::size_t i = 0; i < hotkeys_.size() && i < it->size(); ++i)
		{
			const auto& pair = (*it)[i];
			if (pair.is_array() && pair.size() == 2 && pair[0].is_number() && pair[1].is_number())
			{
				const int mods = pair[0].get<int>();
				const int vk = pair[1].get<int>();
				if (mods >= 0 && mods <= 15 && vk >= 1 && vk <= 254)
					hotkeys_[i] = HotkeyChord{ mods, vk };
			}
		}
	}
	// 均衡器：顶层 "eq"。旧文件没有该键时保持默认（关闭、平直）。
			if (const auto it = j.find("eq");
				it != j.end() && it->is_object())
			{
				const json& e = *it;
				audio::EqSettings eq;
				eq.enabled = get_or<int>(e, "enabled", 0) != 0;
				eq.preamp_db = get_or<double>(e, "preamp", 0.0);
				if (const auto g = e.find("gains"); g != e.end() && g->is_array())
					for (std::size_t i = 0; i < audio::kEqBands &&
						i < g->size(); ++i)
						eq.gains_db[i] = std::clamp(
							(*g)[i].is_number() ? (*g)[i].get<double>() : 0.0,
							-12.0, 12.0);
				eq.preamp_db = std::clamp(eq.preamp_db, -12.0, 12.0);
				eq_ = eq;
			}
			// 交叉淡化：顶层 "crossfade"。旧文件没有该键时保持默认（关闭、4 秒）。
			if (const auto it = j.find("crossfade");
				it != j.end() && it->is_object())
			{
				const json& c = *it;
				CrossfadeSettings cf;
				cf.enabled = get_or<int>(c, "enabled", 0) != 0;
				cf.seconds = std::clamp(get_or<double>(c, "seconds", 4.0),
					0.5, 12.0);
				crossfade_ = cf;
			}
			// MIDI 调音：顶层 "midi_tuning"。旧文件没有该键时用 16 族默认参数。
			if (const auto it = j.find("midi_tuning");
				it != j.end() && it->is_object())
			{
				const json& m = *it;
				audio::MidiTuningSettings t = audio::make_default_tuning();
				t.a4_hz = get_or<double>(m, "a4", 440.0);
				t.scale = audio::tuning_system_from_index(
					get_or<int>(m, "scale", 0));
				t.master_gain = get_or<double>(m, "gain", 0.8);
				t.current_family = get_or<int>(m, "family", 0);
				if (const auto vs = m.find("voices");
					vs != m.end() && vs->is_array())
				{
					for (std::size_t i = 0; i < audio::kTimbreFamilyCount &&
						i < vs->size(); ++i)
					{
						const json& v = (*vs)[i];
						if (!v.is_object())
							continue;
						auto& p = t.voices[i];
						p.harmonics = get_or<int>(v, "harmonics", p.harmonics);
						p.brightness = get_or<double>(v, "brightness", p.brightness);
						p.detune_cents = get_or<double>(v, "detune", p.detune_cents);
						p.vibrato_depth = get_or<double>(v, "vib_depth", p.vibrato_depth);
						p.vibrato_rate = get_or<double>(v, "vib_rate", p.vibrato_rate);
						p.attack_ms = get_or<double>(v, "attack", p.attack_ms);
						p.decay_ms = get_or<double>(v, "decay", p.decay_ms);
						p.sustain = get_or<double>(v, "sustain", p.sustain);
						p.release_ms = get_or<double>(v, "release", p.release_ms);
						p.pan = get_or<double>(v, "pan", p.pan);
						p.level = get_or<double>(v, "level", p.level);
					}
				}
				audio::clamp_tuning(t);
				midi_tuning_ = t;
			}
			// 旧版本可能写有 "midi_backend"；现在 MIDI 固定算法合成，忽略该键。
			}
			else
			{
				// 来自更新版本的文件不强行解释，但内存状态仍可用。
				ok = false;
			}
		}
		catch (...)
		{
			ok = false;
		}
	}

	if (history_.size() > static_cast<std::size_t>(kMaxHistory))
		history_.resize(static_cast<std::size_t>(kMaxHistory));
	ensure_favorite();
	// 旧备份可能仍为 true，不能撤销用户已经关闭的试用。
	const auto version = j.find("schema_version");
	gpu_single_frame_trial_ = primary_read && ok && version != j.end() &&
		version->is_number_integer() && *version == kSchemaVersion &&
		get_or<bool>(j, "gpu_single_frame_trial", false);
	loaded_ = ok;
	return ok;
}

bool PlaybackStore::save() const
{
	try
	{
		const fs::path path = resolve_path();
		json j;
		j["schema_version"] = kSchemaVersion;
		j["saved_at"] = static_cast<std::uint64_t>(std::time(nullptr));
		j["playlists"] = json::array();
		for (const auto& p : playlists_)
			j["playlists"].push_back(playlist_to_json(p));
		j["history"] = json::array();
		for (const auto& h : history_)
			j["history"].push_back(history_to_json(h));
		json s;
		s["queue"] = session_.queue;
		s["current_index"] = session_.current_index;
		s["position_ms"] = session_.position_ms;
	s["page"] = session_.page;
	s["lyrics_offset_ms"] = session_.lyrics_offset_ms;
		s["volume"] = session_.volume;
		s["shuffle"] = session_.shuffle ? 1 : 0;
		s["repeat"] = static_cast<int>(session_.repeat);
		s["muted"] = session_.muted ? 1 : 0;
		s["win_x"] = session_.win_x;
		s["win_y"] = session_.win_y;
		s["win_w"] = session_.win_w;
		s["win_h"] = session_.win_h;
		s["win_maximized"] = session_.win_maximized ? 1 : 0;
		s["desktop_lyrics"] = session_.desktop_lyrics ? 1 : 0;
		s["desktop_lyrics_locked"] = session_.desktop_lyrics_locked ? 1 : 0;
		s["desktop_lyrics_x"] = session_.desktop_lyrics_x;
		s["desktop_lyrics_y"] = session_.desktop_lyrics_y;
		s["mini_x"] = session_.mini_x;
		s["mini_y"] = session_.mini_y;
		s["desktop_lyrics_follow_theme"] =
			session_.desktop_lyrics_follow_theme ? 1 : 0;
		s["desktop_lyrics_color"] =
			static_cast<std::int64_t>(session_.desktop_lyrics_color);
		s["desktop_lyrics_stroke_color"] =
			static_cast<std::int64_t>(session_.desktop_lyrics_stroke_color);
		s["desktop_lyrics_stroke_width"] = session_.desktop_lyrics_stroke_width;
		s["desktop_lyrics_shadow_color"] =
			static_cast<std::int64_t>(session_.desktop_lyrics_shadow_color);
		s["desktop_lyrics_shadow_x"] = session_.desktop_lyrics_shadow_x;
		s["desktop_lyrics_shadow_y"] = session_.desktop_lyrics_shadow_y;
		s["desktop_lyrics_base_color"] =
			static_cast<std::int64_t>(session_.desktop_lyrics_base_color);
		j["theme"] = theme_index_;
	j["language"] = language_;
	j["reduce_animations"] = reduce_animations_ ? 1 : 0;
		j["gpu_single_frame_trial"] = gpu_single_frame_trial_;
	j["song_sort_mode"] = song_sort_mode_;
	j["playback_speed_pct"] = playback_speed_pct_;
	j["rg_enabled"] = rg_enabled_ ? 1 : 0;
	j["minimize_to_tray"] = minimize_to_tray_ ? 1 : 0;
	j["spectrum_centered"] = spectrum_centered_ ? 1 : 0;
	j["spectrum_flow"] = spectrum_flow_ ? 1 : 0;
	j["gpu_prefer_low_power"] = gpu_prefer_low_power_ ? 1 : 0;
	j["output_device_name"] = output_device_name_;
	{
		json arr = json::array();
		for (const auto& c : hotkeys_)
			arr.push_back(json::array({ c.mods, c.vk }));
		j["hotkeys"] = std::move(arr);
	}
	j["session"] = std::move(s);
		json e;
		e["enabled"] = eq_.enabled ? 1 : 0;
		e["preamp"] = eq_.preamp_db;
		e["gains"] = std::vector<double>(
			eq_.gains_db.begin(), eq_.gains_db.end());
		j["eq"] = std::move(e);
		json c;
		c["enabled"] = crossfade_.enabled ? 1 : 0;
		c["seconds"] = crossfade_.seconds;
		j["crossfade"] = std::move(c);
		json m;
		m["a4"] = midi_tuning_.a4_hz;
		m["scale"] = static_cast<int>(midi_tuning_.scale);
		m["gain"] = midi_tuning_.master_gain;
		m["family"] = midi_tuning_.current_family;
		json voices = json::array();
		for (const auto& p : midi_tuning_.voices)
		{
			json v;
			v["harmonics"] = p.harmonics;
			v["brightness"] = p.brightness;
			v["detune"] = p.detune_cents;
			v["vib_depth"] = p.vibrato_depth;
			v["vib_rate"] = p.vibrato_rate;
			v["attack"] = p.attack_ms;
			v["decay"] = p.decay_ms;
			v["sustain"] = p.sustain;
			v["release"] = p.release_ms;
			v["pan"] = p.pan;
			v["level"] = p.level;
			voices.push_back(std::move(v));
		}
		m["voices"] = std::move(voices);
		j["midi_tuning"] = std::move(m);
		const std::string text = j.dump(2);

		std::error_code ec;
		const fs::path dir = path.parent_path();
		if (!dir.empty())
		{
			fs::create_directories(dir, ec);
			if (ec)
				return false;
		}
		const fs::path tmp = fs::path(path.u8string() + u8".tmp");
		const fs::path bak = fs::path(path.u8string() + u8".bak");
		storage::StagedJsonBackup staged;
		if (!staged.may_replace_primary(path, bak, read_backup_candidate))
			return false;
		{
			std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
			if (!f)
				return false;
			f.write(text.data(), static_cast<std::streamsize>(text.size()));
			f.flush();
			if (!f)
				return false;
		}
		std::error_code rename_ec;
		fs::rename(tmp, path, rename_ec);
		if (rename_ec)
		{
			// rename 本身支持替换目标；失败时保留当前主文件，不能先删
			// 主文件再把可能过期的备份提升为新的主文件。
			std::error_code ec2;
			fs::remove(tmp, ec2);
			return false;
		}
		staged.publish_backup(bak);
		return true;
	}
	catch (...)
	{
		return false;
	}
}

const Playlist* PlaybackStore::find_playlist(std::uint64_t id) const
{
	for (const auto& p : playlists_)
		if (p.id == id)
			return &p;
	return nullptr;
}

std::uint64_t PlaybackStore::favorite_id() const
{
	for (const auto& p : playlists_)
		if (p.favorite)
			return p.id;
	return 0;
}

std::uint64_t PlaybackStore::create_playlist(std::string name)
{
	name = trim(std::move(name));
	if (name.empty())
		name = "新建歌单";
	Playlist p;
	p.id = next_id_++;
	p.name = std::move(name);
	p.created_at = static_cast<std::uint64_t>(std::time(nullptr));
	playlists_.push_back(std::move(p));
	return playlists_.back().id;
}

std::uint64_t PlaybackStore::create_smart_playlist(std::string name, int kind,
	std::string text, int number)
{
	name = trim(std::move(name));
	if (name.empty())
		name = "智能歌单";
	Playlist p;
	p.id = next_id_++;
	p.name = std::move(name);
	p.created_at = static_cast<std::uint64_t>(std::time(nullptr));
	p.smart = true;
	p.smart_kind = std::clamp(kind, 0, 4);
	p.smart_text = trim(std::move(text));
	p.smart_number = std::max(0, number);
	playlists_.push_back(std::move(p));
	return playlists_.back().id;
}

void PlaybackStore::set_hotkey(int index, HotkeyChord chord)
{
	if (index < 0 || index >= static_cast<int>(hotkeys_.size()))
		return;
	if (chord.vk < 1 || chord.vk > 254)
		return;
	chord.mods = std::clamp(chord.mods, 0, 15);
	hotkeys_[static_cast<std::size_t>(index)] = chord;
}

bool PlaybackStore::rename_playlist(std::uint64_t id, std::string name)
{
	name = trim(std::move(name));
	if (name.empty())
		return false;
	for (auto& p : playlists_)
	{
		if (p.id != id)
			continue;
		// 内置收藏歌单改名会破坏「收藏」语义，直接拒绝。
		if (p.favorite)
			return false;
		p.name = std::move(name);
		return true;
	}
	return false;
}

bool PlaybackStore::delete_playlist(std::uint64_t id)
{
	const auto it = std::find_if(playlists_.begin(), playlists_.end(),
		[id](const Playlist& p) { return p.id == id; });
	if (it == playlists_.end() || it->favorite)
		return false;
	playlists_.erase(it);
	return true;
}

int PlaybackStore::add_tracks(std::uint64_t id,
	const std::vector<std::string>& paths)
{
	for (auto& p : playlists_)
	{
		if (p.id != id)
			continue;
		if (p.smart)
			return 0;   // 智能歌单按规则生成，不手动增曲
		int added = 0;
		for (const auto& path : paths)
		{
			if (path.empty() || std::find(p.paths.begin(), p.paths.end(), path)
				!= p.paths.end())
				continue;
			p.paths.push_back(path);
			++added;
		}
		return added;
	}
	return 0;
}

bool PlaybackStore::remove_track(std::uint64_t id, std::size_t index)
{
	for (auto& p : playlists_)
	{
		if (p.id != id || p.smart || index >= p.paths.size())
			continue;
		p.paths.erase(p.paths.begin() + static_cast<std::ptrdiff_t>(index));
		return true;
	}
	return false;
}

bool PlaybackStore::move_track(std::uint64_t id, std::size_t from, std::size_t to)
{
	for (auto& p : playlists_)
	{
		if (p.id != id || p.smart || from >= p.paths.size() || to >= p.paths.size() ||
			from == to)
			continue;
		const std::string path = std::move(p.paths[from]);
		p.paths.erase(p.paths.begin() + static_cast<std::ptrdiff_t>(from));
		// to 是「移动后的目标索引」：从前面移到后面时，删除元素已经让
		// 目标位置之前的下标左移一位，直接插入到 to 才是用户看到的位置。
		p.paths.insert(p.paths.begin() + static_cast<std::ptrdiff_t>(to),
			std::move(path));
		return true;
	}
	return false;
}

bool PlaybackStore::clear_tracks(std::uint64_t id)
{
	for (auto& p : playlists_)
	{
		if (p.id != id)
			continue;
		if (p.smart)
			return false;
		p.paths.clear();
		return true;
	}
	return false;
}

bool PlaybackStore::restore_tracks(std::uint64_t id,
	const std::vector<std::string>& paths)
{
	for (auto& p : playlists_)
	{
		if (p.id != id)
			continue;
		if (p.smart)
			return false;
		p.paths = paths;
		return true;
	}
	return false;
}

bool PlaybackStore::insert_track(std::uint64_t id, std::size_t index,
	const std::string& path)
{
	if (path.empty())
		return false;
	for (auto& p : playlists_)
	{
		if (p.id != id)
			continue;
		if (p.smart)
			return false;
		if (std::find(p.paths.begin(), p.paths.end(), path) != p.paths.end())
			return false;
		if (index > p.paths.size())
			index = p.paths.size();
		p.paths.insert(p.paths.begin() + static_cast<std::ptrdiff_t>(index), path);
		return true;
	}
	return false;
}

bool PlaybackStore::restore_playlist(Playlist playlist)
{
	if (playlist.name.empty() || playlist.favorite)
		return false;
	for (const auto& p : playlists_)
		if (p.id == playlist.id)
			return false;
	// 原 id 可能比当前计数器大（删除后再恢复），保证后续新建不会撞号。
	if (playlist.id >= next_id_)
		next_id_ = playlist.id + 1;
	playlists_.push_back(std::move(playlist));
	return true;
}

bool PlaybackStore::toggle_favorite(const std::string& path)
{
	if (path.empty())
		return false;
	for (auto& p : playlists_)
	{
		if (!p.favorite)
			continue;
		const auto it = std::find(p.paths.begin(), p.paths.end(), path);
		if (it != p.paths.end())
		{
			p.paths.erase(it);
			return false;
		}
		p.paths.push_back(path);
		return true;
	}
	return false;
}

bool PlaybackStore::is_favorite(const std::string& path) const
{
	for (const auto& p : playlists_)
	{
		if (!p.favorite)
			continue;
		return std::find(p.paths.begin(), p.paths.end(), path) != p.paths.end();
	}
	return false;
}

int PlaybackStore::replace_path(const std::string& old_path,
	const std::string& new_path)
{
	if (old_path.empty() || new_path.empty() || old_path == new_path)
		return 0;
	int changed = 0;

	for (Playlist& pl : playlists_)
	{
		bool touched = false;
		for (std::string& p : pl.paths)
		{
			if (p == old_path)
			{
				p = new_path;
				touched = true;
			}
		}
		if (!touched)
			continue;
		// 新旧两个路径都在歌单里时，换完就成了重复项，按首次出现去重保序。
		std::vector<std::string> unique;
		unique.reserve(pl.paths.size());
		for (const std::string& p : pl.paths)
			if (std::find(unique.begin(), unique.end(), p) == unique.end())
				unique.push_back(p);
		pl.paths = std::move(unique);
		++changed;
	}

	bool history_touched = false;
	for (HistoryEntry& h : history_)
	{
		if (h.path == old_path)
		{
			h.path = new_path;
			history_touched = true;
		}
	}
	if (history_touched)
	{
		// 历史可能同时存在「旧文件听过的」和「新文件听过的」两条，合并成一条：
		// 次数相加、时间取更近的一次。
		std::vector<HistoryEntry> merged;
		merged.reserve(history_.size());
		for (const HistoryEntry& h : history_)
		{
			auto it = std::find_if(merged.begin(), merged.end(),
				[&h](const HistoryEntry& m) { return m.path == h.path; });
			if (it == merged.end())
			{
				merged.push_back(h);
				continue;
			}
			it->play_count += h.play_count;
			if (h.played_at > it->played_at)
			{
				it->played_at = h.played_at;
				it->title = h.title;
			}
		}
		history_ = std::move(merged);
		++changed;
	}

	for (std::string& p : session_.queue)
	{
		if (p == old_path)
		{
			p = new_path;
			++changed;
		}
	}
	return changed;
}

void PlaybackStore::record_play(const std::string& path, const std::string& title)
{
	if (path.empty())
		return;
	const std::uint64_t now = static_cast<std::uint64_t>(std::time(nullptr));
	auto it = std::find_if(history_.begin(), history_.end(),
		[&](const HistoryEntry& h) { return h.path == path; });
	HistoryEntry entry;
	if (it != history_.end())
	{
		entry = std::move(*it);
		history_.erase(it);
	}
	else
	{
		entry.path = path;
		entry.play_count = 0;
	}
	if (!title.empty())
		entry.title = title;
	entry.played_at = now;
	++entry.play_count;
	// 数组头部即「最近播放」，同秒播放也能保持稳定的先后顺序。
	history_.insert(history_.begin(), std::move(entry));
	if (history_.size() > static_cast<std::size_t>(kMaxHistory))
		history_.resize(static_cast<std::size_t>(kMaxHistory));
}

std::vector<HistoryEntry> PlaybackStore::history(int max) const
{
	if (max <= 0 || static_cast<std::size_t>(max) >= history_.size())
		return history_;
	return std::vector<HistoryEntry>(history_.begin(),
		history_.begin() + static_cast<std::ptrdiff_t>(max));
}

int PlaybackStore::play_count(const std::string& path) const
{
	for (const auto& h : history_)
		if (h.path == path)
			return h.play_count;
	return 0;
}

std::size_t PlaybackStore::total_plays() const
{
	std::size_t total = 0;
	for (const auto& h : history_)
		total += static_cast<std::size_t>(std::max(0, h.play_count));
	return total;
}

} // namespace music::playback
