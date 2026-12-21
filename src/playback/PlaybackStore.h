#pragma once

// M4：歌单、播放历史与「上次播放」会话状态的 JSON 持久化。
//
// 与曲库 library.json 分开存放，避免播放历史/进度这类高频变更反复重写
// 几万首曲目的大文件。所有接口只在 UI 主线程调用，内部不加锁。

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include "../audio/Dsp.h"
#include "../audio/MidiBackend.h"
#include "../audio/MidiTuning.h"

namespace music::playback {

struct Playlist {
	std::uint64_t id = 0;
	std::string name;
	bool favorite = false;              // 内置「我喜欢的音乐」，不可删除
	std::uint64_t created_at = 0;
	std::vector<std::string> paths;      // UTF-8 绝对路径（智能歌单恒空，按规则生成）

	// 智能歌单：按规则从曲库实时生成曲目，不手动增删。
	// kind: 0 流派包含(text) / 1 艺术家包含(text) / 2 播放次数≥(number) /
	//       3 年份≥(number) / 4 最近添加天数内(number)
	bool smart = false;
	int smart_kind = 0;
	std::string smart_text;
	int smart_number = 0;
};

struct HistoryEntry {
	std::string path;                    // UTF-8 绝对路径（唯一键）
	std::string title;
	std::uint64_t played_at = 0;         // 最近一次播放（Unix 秒）
	int play_count = 0;
};

// 循环模式：关闭 / 列表循环 / 单曲循环。落盘时写 0/1/2，
// 旧版本文件里的 "repeat": 1 会被自然解释成列表循环。
enum class RepeatMode {
	Off = 0,
	All = 1,
	One = 2,
};

inline RepeatMode repeat_from_int(int v)
{
	if (v <= 0)
		return RepeatMode::Off;
	if (v >= 2)
		return RepeatMode::One;
	return RepeatMode::All;
}

// 交叉淡化：自动切歌时新旧两首在淡出/淡入中重叠播放。
struct CrossfadeSettings {
	bool enabled = false;
	double seconds = 4.0;               // 0.5–12 秒
};

// 全局快捷键组合：mods 与 Win32 MOD_* 对齐（1=Alt 2=Ctrl 4=Shift 8=Win，
// MOD_NOREPEAT 由注册时恒加），vk 为 Win32 虚拟键码。
struct HotkeyChord {
	int mods = 0;
	int vk = 0;
};

// 退出时保存、启动时恢复的播放现场。
struct SessionState {
	std::vector<std::string> queue;      // UTF-8 路径，顺序即队列顺序
	std::int64_t current_index = -1;     // -1 表示无当前曲目
	double position_ms = 0.0;
	// 上次所在页面序号（VguiHost 的 Page 枚举序；歌词页存其返回页）。
	// 旧文件缺键时为 0（首页）。
	int page = 0;
	// 用户校准的歌词偏移（毫秒，正值 = 歌词提前，与 LRC [offset:] 同口径）。
	int lyrics_offset_ms = 0;
	float volume = 0.8f;
	bool shuffle = false;
	RepeatMode repeat = RepeatMode::Off;
	bool muted = false;

	// 窗口状态记忆：win_w/h 为 0 表示未记录（旧版本 JSON），不恢复；
	// win_x/y 用 -32000（屏幕外的哨兵值）表示未记录。
	std::int32_t win_x = -32000;
	std::int32_t win_y = -32000;
	std::int32_t win_w = 0;
	std::int32_t win_h = 0;
	bool win_maximized = false;

	// 桌面歌词浮层：开关、锁定状态与窗口位置（-32000 表示未记录）。
	bool desktop_lyrics = false;
	bool desktop_lyrics_locked = true;
	std::int32_t desktop_lyrics_x = -32000;
	std::int32_t desktop_lyrics_y = -32000;
	// 迷你播放器窗口位置（-32000 表示未记录）。
	std::int32_t mini_x = -32000;
	std::int32_t mini_y = -32000;
	// 外观：歌词色是否跟随主题强调色；独立歌词色/描边色/文本底色/阴影色
	// 统一按 0xAARRGGBB 保存。歌词色只使用 RGB；描边色、文本底色和阴影色
	// 的 alpha 决定其透明度。描边宽度与阴影偏移按逻辑像素保存。
	bool desktop_lyrics_follow_theme = true;
	std::uint32_t desktop_lyrics_color = 0xFF4C8DFF;
	std::uint32_t desktop_lyrics_stroke_color = 0xFF7FB8FF;
	float desktop_lyrics_stroke_width = 1.6f;
	std::uint32_t desktop_lyrics_shadow_color = 0x9E000000;
	float desktop_lyrics_shadow_x = 1.6f;
	float desktop_lyrics_shadow_y = 1.6f;
	std::uint32_t desktop_lyrics_base_color = 0xFFFFFFFF;
};

class PlaybackStore {
public:
	static constexpr int kMaxHistory = 200;

	// 默认与 library.json 同目录：%APPDATA%\music\MusicPlayer\playback.json；
	// 程序目录下有 portable.flag 时走 .\data\playback.json。
	static std::filesystem::path default_storage_path();

	void set_storage_path(std::filesystem::path p);
	const std::filesystem::path& storage_path() const { return storage_path_; }

	// 启动时读取。文件不存在/损坏时尝试 .bak；即使没读到数据也会初始化
	// 内置收藏歌单，保证 UI 可以直接使用。
	bool load();
	// 不覆盖已识别的新版主文件；原子替换后尽力将核验过的旧主文件轮换为 .bak。
	bool save() const;
	bool loaded() const { return loaded_; }

	// ---- 歌单 ----
	const std::vector<Playlist>& playlists() const { return playlists_; }
	const Playlist* find_playlist(std::uint64_t id) const;
	std::uint64_t favorite_id() const;

	std::uint64_t create_playlist(std::string name);
	std::uint64_t create_smart_playlist(std::string name, int kind,
		std::string text, int number);
	bool rename_playlist(std::uint64_t id, std::string name);
	bool delete_playlist(std::uint64_t id);
	// 追加曲目，按路径去重；返回实际新增数量。
	int add_tracks(std::uint64_t id, const std::vector<std::string>& paths);
	bool remove_track(std::uint64_t id, std::size_t index);
	bool move_track(std::uint64_t id, std::size_t from, std::size_t to);
	// 清空歌单全部曲目（歌单本身保留，内置收藏歌单也允许）；找不到返回 false。
	bool clear_tracks(std::uint64_t id);
	// 撤销用：把路径插回指定位置（index 越界则追加到末尾）。
	// 路径已存在时返回 false，不产生重复项。
	bool insert_track(std::uint64_t id, std::size_t index, const std::string& path);
	// 撤销用：把删除掉的歌单（含原始 id 与曲目）整份放回。
	bool restore_playlist(Playlist playlist);
	// 撤销用：把清空前的整批路径原样放回（替换现有内容，恢复完整顺序）。
	bool restore_tracks(std::uint64_t id, const std::vector<std::string>& paths);

	bool toggle_favorite(const std::string& path);
	bool is_favorite(const std::string& path) const;

	// 曲目文件被移动/重命名后，把歌单、播放历史与会话队列里的旧路径统一
	// 换掉（否则下次启动还是指向已不存在的文件）。换完会合并因此产生的
	// 重复条目。返回被改写的条目数，0 表示没有任何地方用到这个路径。
	int replace_path(const std::string& old_path, const std::string& new_path);

	// ---- 播放历史 ----
	void record_play(const std::string& path, const std::string& title);
	// 按最近播放倒序，max <= 0 表示全部。
	std::vector<HistoryEntry> history(int max) const;
	int play_count(const std::string& path) const;
	std::size_t total_plays() const;

	// ---- 播放现场 ----
	const SessionState& session() const { return session_; }
	void set_session(SessionState s) { session_ = std::move(s); }

	// ---- 外观 ----
	// 配色主题（kThemes 下标）。越界值由 UI 侧钳制；旧文件缺键时为 0（暗色）。
	int theme_index() const { return theme_index_; }
	void set_theme_index(int i) { theme_index_ = i; }
	// 界面语言："zh"（默认）/ "en"。旧文件缺键时为 "zh"。
	const std::string& language() const { return language_; }
	void set_language(std::string s) { language_ = std::move(s); }
	// 「减少动画」偏好；旧文件缺键时为 false。
	bool reduce_animations() const { return reduce_animations_; }
	void set_reduce_animations(bool on) { reduce_animations_ = on; }
	// 歌曲页排序（0=专辑默认序，其余见 VguiHost 的模式表）；旧文件缺键时为 0。
	int song_sort_mode() const { return song_sort_mode_; }
	void set_song_sort_mode(int m) { song_sort_mode_ = m; }
	// 播放速度百分比（50–200，100 = 原速）；旧文件缺键时为 100。
	int playback_speed_pct() const { return playback_speed_pct_; }
	void set_playback_speed_pct(int p) { playback_speed_pct_ = p; }
	// Vulkan/VSYNC 单在途帧试用；只从主文件恢复明确授权。
	bool gpu_single_frame_trial() const { return gpu_single_frame_trial_; }
	void set_gpu_single_frame_trial(bool on) { gpu_single_frame_trial_ = on; }
	// 多显卡机器优先使用低功耗（集成）GPU；启动创建 GPU 设备前读取。
	bool gpu_prefer_low_power() const { return gpu_prefer_low_power_; }
	void set_gpu_prefer_low_power(bool on) { gpu_prefer_low_power_ = on; }
	// ReplayGain 开关；旧文件缺键时为 false。
	bool rg_enabled() const { return rg_enabled_; }
	void set_rg_enabled(bool on) { rg_enabled_ = on; }
	// 最小化到托盘：点最小化按钮时隐藏到系统托盘而非进任务栏；旧文件缺键时为 false。
	bool minimize_to_tray() const { return minimize_to_tray_; }
	void set_minimize_to_tray(bool on) { minimize_to_tray_ = on; }
	// 歌词频谱「中央对称」样式（低频居中，中间高两边低）。
	bool spectrum_centered() const { return spectrum_centered_; }
	void set_spectrum_centered(bool on) { spectrum_centered_ = on; }
	// 歌词频谱「流光变换」配色（彩虹色相随位置与时间流动）。
	bool spectrum_flow() const { return spectrum_flow_; }
	void set_spectrum_flow(bool on) { spectrum_flow_ = on; }
	// 全局快捷键（顺序：播放/暂停、下一首、上一首、音量+、音量-）。
	const std::array<HotkeyChord, 5>& hotkeys() const { return hotkeys_; }
	void set_hotkey(int index, HotkeyChord chord);

	// 输出设备名（按名字保存：SDL 设备 id 跨启动不稳定）；空 = 系统默认。
	const std::string& output_device_name() const { return output_device_name_; }
	void set_output_device_name(std::string s) { output_device_name_ = std::move(s); }

	// ---- 均衡器 ----
	// 只更新内存；由帧循环的 5 秒节流写盘与退出强制写盘带走（滑杆拖动
	// 时每帧都可能变化，立即写盘会产生大量小 IO）。
	const audio::EqSettings& eq() const { return eq_; }
	void set_eq(audio::EqSettings s) { eq_ = s; }

	// ---- 交叉淡化 ----
	// 与均衡器一样只更新内存，由 5 秒节流与退出写盘带走（拖动滑杆时
	// 不产生 IO）；开关切换属结构性设置，UI 会立即 persist_now。
	const CrossfadeSettings& crossfade() const { return crossfade_; }
	void set_crossfade(CrossfadeSettings s) { crossfade_ = s; }

	// ---- MIDI 调音（实验）----
	// 调音参数直接决定算法合成的播放效果。
	const audio::MidiTuningSettings& midi_tuning() const { return midi_tuning_; }
	void set_midi_tuning(audio::MidiTuningSettings s)
	{
		midi_tuning_ = s;
		audio::clamp_tuning(midi_tuning_);
	}
	// 组装供播放引擎使用的 MIDI 调音配置。
	audio::MidiConfig midi_config() const
	{
		audio::MidiConfig c;
		c.tuning = midi_tuning_;
		return c;
	}

private:
	void ensure_favorite();
	std::filesystem::path resolve_path() const;

	std::filesystem::path storage_path_;
	std::vector<Playlist> playlists_;
	std::vector<HistoryEntry> history_;
	SessionState session_;
	audio::EqSettings eq_;
	CrossfadeSettings crossfade_;
	audio::MidiTuningSettings midi_tuning_;
	std::uint64_t next_id_ = 1;
	int theme_index_ = 0;
	std::string language_ = "zh";
	bool reduce_animations_ = false;
	int song_sort_mode_ = 0;
	int playback_speed_pct_ = 100;
	bool gpu_single_frame_trial_ = false;
	bool gpu_prefer_low_power_ = false;
	bool rg_enabled_ = false;
	bool minimize_to_tray_ = false;
	bool spectrum_centered_ = false;
	bool spectrum_flow_ = false;
	std::string output_device_name_;
	// 默认 Ctrl+Alt+Space/→/←/↑/↓（VK_SPACE=0x20 等，数值见设置页说明）。
	std::array<HotkeyChord, 5> hotkeys_ = { HotkeyChord{ 3, 0x20 }, HotkeyChord{ 3, 0x27 },
		HotkeyChord{ 3, 0x25 }, HotkeyChord{ 3, 0x26 }, HotkeyChord{ 3, 0x28 } };
	bool loaded_ = false;
};

} // namespace music::playback
