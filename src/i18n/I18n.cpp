#include "I18n.h"

#include <vgui/vgui.h>

#include <cstdarg>
#include <cstdio>
#include <string>
#include <vector>

namespace music::i18n {
namespace {

Language g_language = Language::Chinese;
vgui_context* g_ctx = nullptr;

// 中英词条表。中文原文作 key，英文译文作 value。
// 片段词条（含首尾空格/标点）用于动态拼接：两种语言语序大体一致，
// 逐段翻译后拼出的句子足以正确达意；少数语序差异大的句子在 UI 侧
// 用 trf() 模板化整体翻译（见 VguiHost.cpp）。
struct Entry { const char* zh; const char* en; };

constexpr Entry kEntries[] = {
	// "中文" 是语言名称本身，两种语言下都保留原生写法，不加入翻译表。
	// 中文引号/括号片段：动态拼接歌名、歌单名时中英标点不同，逐段替换。
	{"「", "\""},
	{"」", "\""},
	{"」：", "\": "},
	{"」（", "\" ("},
	{"」）", "\")"},
	{"（", " ("},
	{"）", ")"},
	{" 个歌单 · ", " playlists · "},
	{"已改为仅扫描顶层目录，正在重新扫描…", "Top-level-only scanning enabled, rescanning..."},
	{"已新建歌单", "Playlist created"},
	{"已暂停", "Paused"},
	{"已清空「", "Cleared \""},
	{"已清空播放队列", "Playback queue cleared"},
	{"已清空曲库，正在重新扫描…", "Library cleared, rescanning..."},
	{"已移除目录，正在重新扫描…", "Folder removed, rescanning..."},
	{" / 更新 ", " / Update "},
	{" / 移除 ", " / Remove "},
	{" · 回车立即应用，Esc 清除", " · Enter to apply, Esc to clear"},
	{" · 当前配置 ", " · Current settings "},
	{" · 按专辑分组，精确匹配置顶", " · Group by album, exact matches first"},
	{" · 文件缺失", " · File missing"},
	{" · 更新 ", " · Update "},
	{" · 未变化 ", " · Unchanged "},
	{" · 示例数据（M3 接入后可用）", " · Sample data (available after M3 integration)"},
	{" · 移除 ", " · Remove "},
	{" · 跳过 ", " · Skipped "},
	{" 个不支持的文件", " unsupported files"},
	{" 个扫描目录与 ", " scan folders and "},
	{" 个扫描目录，正在扫描…", " scan folders, scanning..."},
	{" 个目录", " folders"},
	{" 个目录正在扫描）", " folders scanning)"},
	{" 个缺失文件", " missing files"},
	{" 个重复", " duplicates"},
	{" 分钟", " min"},
	{" 分钟后暂停播放", " min, then pause"},
	{" 声道", " channels"},
	{" 张", " items"},
	{" 张 · 上限 ", " items · Limit "},
	{" 张 · 已回收 ", " items · Reclaimed "},
	{" 张专辑", " albums"},
	{" 张）", " items)"},
	{" 条播放记录 · 累计播放 ", " play records · Total plays "},
	{" 次", " times"},
	{" 毫秒", " ms"},
	{" 秒", " sec"},
	{" 首", " tracks"},
	{" 首 · ", " tracks · "},
	{" 首 · 绝对 ", " tracks · Absolute "},
	{" 首到「", " tracks to \""},
	{" 首并开始播放", " tracks and start playing"},
	{" 首文件缺失（目录可能已移动或磁盘未连接，接回来重新扫描即可恢复）", " tracks missing (folder may have moved or disk disconnected; reconnect and rescan to restore)"},
	{" 首曲目", " tracks"},
	{" 首曲目（磁盘上的音乐文件不受影响，重新扫描即可恢复）。", " tracks (music files on disk are untouched; rescan to restore)."},
	{" 首未列出", " tracks not listed"},
	{" 首）", " tracks)"},
	{" 首），按 Ctrl+Z 可恢复", " tracks), press Ctrl+Z to undo"},
	{" 首），按播放继续", " tracks), press Play to continue"},
	{" 首）：", " tracks):"},
	{" 首，已只加入本专辑 ", " tracks, only added to this album "},
	{"%.1f 像素", "%.1f px"},
	{"%.1f 秒", "%.1f sec"},
	{"%d 谐波", "%d harmonics"},
	{"%u 分 %u 秒后暂停", "Pause after %u min %u sec"},
	{"%u 秒后暂停", "Pause after %u sec"},
	{"0 首", "0 tracks"},
	{"1 帧试用仅支持 Vulkan/VSYNC；本次使用渲染后端默认设置。", "1-frame trial is Vulkan/VSYNC only; using renderer defaults this run."},
	{"16 个音色族 × 每族 11 项参数，可配组合约 10^22 种。", "16 instrument families × 11 parameters each, about 10^22 combinations."},
	{"A4 基准", "A4 reference"},
	{"Ctrl+T 依次循环切换；主题选择随 playback.json 持久化", "Ctrl+T to cycle; theme choice is saved in playback.json"},
	{"Esc / L 返回", "Esc / L to go back"},
	{"M3U8 播放列表", "M3U8 playlist"},
	{"MIDI 调音（实验）", "MIDI tuning (experimental)"},
	{"kNavLabels 与图标表顺序不一致", "kNavLabels and icon table are out of order"},
	{"… 还有 ", "... plus "},
	{"← 返回专辑", "← Back to album"},
	{"「我喜欢的音乐」不能删除", "\"My Favorites\" cannot be deleted"},
	{"「我喜欢的音乐」不能重命名", "\"My Favorites\" cannot be renamed"},
	{"」已不存在或已包含这首", "\" no longer exists or already contains this track"},
	{"」已不存在，无法恢复曲目", "\" no longer exists; cannot restore tracks"},
	{"」的 ", "\" 's "},
	{"」的专辑", "\" 's album"},
	{"」里已经有这首了", "\" already contains this track"},
	{"」（曲库 M3 接入后可播放）", "\" (playable after library M3 integration)"},
	{"」：共 ", "\": "},
	{"」？曲目文件不会被删除，删除后可按 Ctrl+Z 撤销。", "\"? Track files are not deleted; press Ctrl+Z to undo."},
	{"上一首", "Previous"},
	{"下一首", "Next"},
	{"下一首队列（", "Up next ("},
	{"下一首：", "Next: "},
	{"下一首：单曲循环", "Next: Repeat one"},
	{"下一首：单曲循环 · ", "Next: Repeat one · "},
	{"下一首：队列已播完", "Next: Queue finished"},
	{"下一首：随机播放", "Next: Shuffle"},
	{"下午好", "Good afternoon"},
	{"专辑", "Album"},
	{"专辑 · ", "Album · "},
	{"中午好", "Good noon"},
	{"交叉淡化（自动切歌平滑过渡）", "Crossfade (smooth track transitions)"},
	{"亮度", "Brightness"},
	{"亮色", "Light"},
	{"人声", "Vocals"},
	{"从歌单移除", "Remove from playlist"},
	{"从队列移除", "Remove from queue"},
	{"优先使用集成显卡（低功耗，重启后生效）", "Prefer integrated GPU (low power, takes effect after restart)"},
	{"低音增强", "Bass boost"},
	{"保存为歌单", "Save as playlist"},
	{"保存队列为歌单", "Save queue as playlist"},
	{"信号", "Signal"},
	{"先选择一个歌单再导入", "Select a playlist before importing"},
	{"先选择一个歌单再导出", "Select a playlist before exporting"},
	{"共 ", ""},
	{"关于", "About"},
	{"关闭", "Close"},
	{"关闭后仅扫描各目录顶层，子目录曲目将从曲库移除（重新开启即恢复）", "When off, only the top level of each folder is scanned; subdirectory tracks are removed from the library (re-enable to restore)"},
	{"其中 ", "of which "},
	{"内嵌歌词", "Embedded lyrics"},
	{"内嵌歌词 · 无时间轴", "Embedded lyrics · No timestamps"},
	{"内置收藏歌单不能删除", "The built-in favorites playlist cannot be deleted"},
	{"凌晨好", "Good early morning"},
	{"减少动画（悬停/勾选不再过渡）", "Reduce animations (no hover/check transitions)"},
	{"列表共 ", "List has "},
	{"列表循环：关", "Repeat all: Off"},
	{"列表循环：开", "Repeat all: On"},
	{"删除", "Delete"},
	{"删除歌单", "Delete playlist"},
	{"前级", "Preamp"},
	{"前进 ", "Forward "},
	{"加入「我喜欢的音乐」", "Add to \"My Favorites\""},
	{"加入下一首队列", "Add to up next"},
	{"加入歌单 · ", "Add to playlist · "},
	{"动画已恢复", "Animations restored"},
	{"十段图形均衡与前级增益：竖排滑杆可直接拖动，", "10-band graphic EQ with preamp: drag the vertical sliders,"},
	{"单声道", "Mono"},
	{"单曲循环", "Repeat one"},
	{"即将暂停", "Pausing soon"},
	{"双击播放整张歌单；右键可移除 / 加入其他歌单；拖动行可调整顺序；「清空歌单」与移除都可用 Ctrl+Z 撤销", "Double-click to play the whole playlist; right-click to remove / add to another playlist; drag rows to reorder; \"Clear playlist\" and removal can be undone with Ctrl+Z"},
	{"取消", "Cancel"},
	{"取消收藏", "Remove from favorites"},
	{"取消静音", "Unmute"},
	{"古典", "Classical"},
	{"右 %.0f%%", "Right %.0f%%"},
	{"右键曲目可移除 / 加入歌单；拖动行可调整顺序；Ctrl+Z 撤销移除", "Right-click a track to remove / add to playlist; drag rows to reorder; Ctrl+Z to undo removal"},
	{"后退 ", "Back "},
	{"启用均衡器", "Enable equalizer"},
	{"响度归一已关闭", "Loudness normalization off"},
	{"响度归一已开启", "Loudness normalization on"},
	{"均衡器", "Equalizer"},
	{"均衡器与交叉淡化即时生效。", "Equalizer and crossfade take effect immediately."},
	{"均衡器设置", "Equalizer settings"},
	{"基于 SDL3 · vgui · C++23", "Built with SDL3 · vgui · C++23"},
	{"声像", "Pan"},
	{"复制文件路径", "Copy file path"},
	{"外观", "Appearance"},
	{"多显卡机器可切换；切换后需要重启播放器。", "Switchable on multi-GPU systems; requires a restart."},
	{"夜航", "Night Flight"},
	{"失谐", "Detune"},
	{"导入", "Import"},
	{"导入 M3U / M3U8 播放列表", "Import M3U / M3U8 playlist"},
	{"导入 M3U8", "Import M3U8"},
	{"导入失败：", "Import failed: "},
	{"导出", "Export"},
	{"导出 M3U8", "Export M3U8"},
	{"导出 M3U8 播放列表", "Export M3U8 playlist"},
	{"导出失败：", "Export failed: "},
	{"封面内存缓存 ", "Cover memory cache "},
	{"封面纹理缓存 ", "Cover texture cache "},
	{"居中", "Center"},
	{"左 %.0f%%", "Left %.0f%%"},
	{"已从上次位置继续", "Resumed from last position"},
	{"已从歌单移除：", "Removed from playlist: "},
	{"已从队列移除：", "Removed from queue: "},
	{"已保存 1 帧试用，重启后生效", "1-frame trial saved, takes effect after restart"},
	{"已入库 ", "Added to library "},
	{"已关闭 1 帧试用，重启后使用默认设置", "1-frame trial disabled; defaults will be used after restart"},
	{"已关闭：可在播放栏点「词」或按 Ctrl+Shift+L 开启", "Off: click \"Lyrics\" in the player bar or press Ctrl+Shift+L to enable"},
	{"已关闭：每首播完停止片刻再切下一首", "Off: pause briefly between tracks"},
	{"已关闭：音频直通输出，不做任何处理", "Off: audio passes through unprocessed"},
	{"已减少动画", "Animations reduced"},
	{"已删除歌单：", "Deleted playlist: "},
	{"已加入 ", "Added "},
	{"已加入「", "Added to \""},
	{"已加入「我喜欢的音乐」", "Added to \"My Favorites\""},
	{"已加入下一首队列：", "Added to up next: "},
	{"已加入队列：", "Added to queue: "},
	{"已取消收藏", "Removed from favorites"},
	{"已复制文件路径", "File path copied"},
	{"已定位，播放数据未保存", "Located; playback data not saved"},
	{"已导入 ", "Imported "},
	{"已导出 ", "Exported "},
	{"已开启递归扫描，正在重新扫描…", "Recursive scan enabled, rescanning..."},
	{"已开启：锁定状态鼠标穿透；点歌词右上角锁图标解锁后可拖动", "On: mouse passes through when locked; click the lock icon at top-right to unlock and drag"},
	{"已恢复「", "Restored \""},
	{"已恢复上次队列（", "Restored last queue ("},
	{"已恢复歌单「", "Restored playlist \""},
	{"已把队列保存为歌单", "Queue saved as playlist"},
	{"已撤销移除：", "Undo removal: "},
	{"已设为优先使用独立显卡，重启后生效", "Set to prefer discrete GPU, takes effect after restart"},
	{"已设为优先使用集成显卡，重启后生效", "Set to prefer integrated GPU, takes effect after restart"},
	{"已调整队列顺序", "Queue order adjusted"},
	{"已跳转到所选歌词", "Jumped to selected lyric"},
	{"已跳过无法播放的下一首：", "Skipped unplayable next track: "},
	{"已重命名歌单", "Playlist renamed"},
	{"已重新定位：", "Relocated: "},
	{"已静音（M 恢复）", "Muted (press M to restore)"},
	{"平直", "Flat"},
	{"序曲", "Overture"},
	{"延音", "Sustain"},
	{"当前使用独立歌词色；点下方色块选择颜色", "Using custom lyric color; click the swatch below to choose"},
	{"当前播放队列", "Current queue"},
	{"当前没有正在播放的歌曲", "Nothing is playing"},
	{"当前生效：本曲临近结尾时下一首淡入、本曲淡出，无缝衔接", "Active: as this track nears its end, the next fades in and this fades out for a seamless transition"},
	{"当前生效：输出先过前级增益，再逐段滤波", "Active: output passes through preamp gain, then band filters"},
	{"当前跟随主题：当前行高亮使用主题强调色", "Following theme: the current line uses the theme accent color"},
	{"律制", "Temperament"},
	{"性能", "Performance"},
	{"总音量", "Master volume"},
	{"恢复曲目失败", "Failed to restore tracks"},
	{"恢复歌单失败（可能已存在同名歌单）", "Failed to restore playlist (a playlist with the same name may exist)"},
	{"恢复默认", "Restore defaults"},
	{"恢复默认颜色", "Restore default colors"},
	{"我的歌单", "My Playlists"},
	{"我的队列", "My Queue"},
	{"所有文件", "All files"},
	{"手动滚动查看歌词", "Scroll manually to view lyrics"},
	{"打开", "Open"},
	{"打开均衡器…", "Open equalizer..."},
	{"打开文件失败：", "Failed to open file: "},
	{"打开文件夹失败：", "Failed to open folder: "},
	{"打开本地音频文件即可加入播放队列", "Open a local audio file to add it to the queue"},
	{"打开音频", "Open audio"},
	{"打开音频文件", "Open audio file"},
	{"扫描包含子文件夹", "Include subfolders"},
	{"扫描完成，曲库未保存", "Scan complete, library not saved"},
	{"扫描明细仅在当前会话中保留。", "Scan details are kept for this session only."},
	{"扫描曲库", "Scan library"},
	{"扫描此文件夹", "Scan this folder"},
	{"扫描目录", "Scan folders"},
	{"扫描结果", "Scan results"},
	{"把与歌曲同名的 .lrc 或 .krc 放在音频同目录即可显示", "Place a .lrc or .krc file with the same name beside the audio to display lyrics"},
	{"拖入的文件都不是受支持的音频格式", "None of the dropped files are supported audio formats"},
	{"拖动歌词移动位置 · 点击右上角锁图标锁定", "Drag lyrics to move · click the lock icon at top-right to lock"},
	{"拖动竖排滑杆或直接在下方输入 dB 数值，改动即时生效", "Drag the vertical sliders or type dB values below; changes apply immediately"},
	{"按曲目响度归一", "Normalize volume by track loudness"},
	{"按钮没显示", "Button not shown"},
	{"描边与阴影即时生效，并随播放现场一起保存", "Stroke and shadow apply immediately and are saved with the session"},
	{"描边宽度", "Stroke width"},
	{"描边颜色", "Stroke color"},
	{"搜索「", "Search for \""},
	{"搜索歌曲、专辑、艺术家…", "Search songs, albums, artists..."},
	{"摇滚", "Rock"},
	{"播放", "Play"},
	{"播放 / 暂停", "Play / Pause"},
	{"播放中", "Playing"},
	{"播放出错", "Playback error"},
	{"播放列表", "Playlist"},
	{"播放数据", "Playback data"},
	{"播放次数", "Play count"},
	{"播放歌单", "Play playlist"},
	{"播放歌单「", "Play playlist \""},
	{"播放歌曲后显示歌词", "Show lyrics when a song plays"},
	{"播放结束", "Playback ended"},
	{"支持一次选中多个文件夹。", "You can select multiple folders at once."},
	{"支持普通 LRC、增强 LRC 与 KRC 逐字歌词", "Supports plain LRC, enhanced LRC and word-by-word KRC"},
	{"数据文件：", "Data file: "},
	{"文件缺失，无法播放：", "File missing, cannot play: "},
	{"文件缺失：", "File missing: "},
	{"文字阴影颜色；把透明度调到 0% 即可关闭阴影", "Text shadow color; set opacity to 0% to disable the shadow"},
	{"文本底色（未播放部分）", "Text background (unplayed portion)"},
	{"新增", "Add"},
	{"新增 ", "Added "},
	{"新建 / 重命名 / 删除歌单；右键曲目可加入歌单或收藏", "Create / rename / delete playlists; right-click a track to add to a playlist or favorites"},
	{"新建歌单", "New playlist"},
	{"早上好", "Good morning"},
	{"时长", "Duration"},
	{"显示更多（还有 ", "Show more ("},
	{"晚上好", "Good evening"},
	{"暂无歌词", "No lyrics"},
	{"暂无艺术家", "No artists"},
	{"暗紫", "Dark purple"},
	{"暗色", "Dark"},
	{"曜石黑", "Obsidian"},
	{"曲库", "Library"},
	{"曲库已保存：", "Library saved: "},
	{"曲库格式：", "Library format: "},
	{"曲库还没有扫描目录", "No scan folders in the library yet"},
	{"更新", "Update"},
	{"最近一次扫描的保存状态见「扫描结果」。", "See \"Scan results\" for the latest scan's save status."},
	{"最近播放", "Recently played"},
	{"最近添加", "Recently added"},
	{"未在播放", "Not playing"},
	{"未找到可用歌词", "No lyrics found"},
	{"未播放的歌词文字颜色（可调透明度）；进度经过后改用歌词颜色", "Color for unplayed lyric text (opacity adjustable); switches to lyric color once passed"},
	{"未标记专辑", "Unlabeled album"},
	{"未知", "Unknown"},
	{"未知艺术家", "Unknown artist"},
	{"未知错误", "Unknown error"},
	{"未能确认保存，显卡设置已复原", "Could not confirm save; GPU setting reverted"},
	{"未能确认保存，试用开关已复原", "Could not confirm save; trial toggle reverted"},
	{"本会话还没有扫描记录。点顶栏「扫描曲库」选择音乐文件夹，", "No scans this session. Click \"Scan library\" in the top bar to choose a music folder,"},
	{"本地音乐库", "Local music library"},
	{"本次使用默认 2 帧。", "Using the default 2 frames this run."},
	{"本次安全回退到 2 帧；保存的开关不受影响。", "Safely fell back to 2 frames; the saved setting is unaffected."},
	{"本次扫描", "This scan"},
	{"本次扫描已保存到曲库。", "This scan was saved to the library."},
	{"本次扫描未能写入曲库文件。", "This scan could not be written to the library file."},
	{"本次扫描没有变化，所有曲目已复用", "No changes in this scan; all tracks reused"},
	{"本次正在试用 1 帧。", "Trialing 1 frame this run."},
	{"林间信号", "Forest Signal"},
	{"查看全部", "View all"},
	{"标题", "Title"},
	{"桌面歌词", "Desktop lyrics"},
	{"桌面歌词已关闭", "Desktop lyrics off"},
	{"桌面歌词已开启 · 锁定后鼠标穿透，点右上角锁图标解锁拖动", "Desktop lyrics on · mouse passes through when locked; click the lock icon at top-right to unlock and drag"},
	{"桌面歌词配色已恢复默认", "Desktop lyric colors restored to defaults"},
	{"桌面歌词（Ctrl+Shift+L）", "Desktop lyrics (Ctrl+Shift+L)"},
	{"桌面歌词（透明置顶、跟随进度染色）", "Desktop lyrics (transparent, on top, follows playback)"},
	{"森林绿", "Forest green"},
	{"棱镜乐团", "Prism Orchestra"},
	{"歌单", "Playlists"},
	{"歌单与播放历史即时写入；队列、进度、音量、模式每 5 秒及退出时保存", "Playlists and history are written immediately; queue, progress, volume and mode save every 5 seconds and on exit"},
	{"歌单详情", "Playlist details"},
	{"歌单里还没有歌曲", "No songs in this playlist yet"},
	{"歌曲", "Songs"},
	{"歌曲信息", "Song info"},
	{"歌词", "Lyrics"},
	{"歌词频谱中央对称（中间高两边低）", "Lyric spectrum centered (tall in the middle)"},
	{"歌词频谱流光变换（彩虹流动）", "Lyric spectrum flowing rainbow"},
	{"歌词颜色", "Lyric color"},
	{"歌词颜色跟随主题强调色", "Lyric color follows theme accent"},
	{"歌词：", "Lyrics: "},
	{"正在加载…", "Loading..."},
	{"正在扫描曲库…", "Scanning library..."},
	{"正在扫描，请稍候…", "Scanning, please wait..."},
	{"正在读取歌词…", "Loading lyrics..."},
	{"正在重新扫描…", "Rescanning..."},
	{"每段底端数值框支持精确输入，改动即时生效", "The value box under each band allows precise input; changes apply immediately"},
	{"没变化", "No changes"},
	{"没有匹配「", "No match for \""},
	{"没有匹配的歌曲", "No matching songs"},
	{"没有可撤销的操作", "Nothing to undo"},
	{"没有带时间轴的歌词", "No time-synced lyrics"},
	{"流行", "Pop"},
	{"浏览专辑", "Browse albums"},
	{"浏览曲库", "Browse library"},
	{"淡粉红", "Pink"},
	{"深空蓝", "Deep blue"},
	{"添加到队列", "Add to queue"},
	{"清空曲库", "Clear library"},
	{"清空歌单", "Clear playlist"},
	{"清空队列", "Clear queue"},
	{"清除", "Clear"},
	{"潮汐", "Tide"},
	{"潮汐之间", "Between Tides"},
	{"点下去做什么", "What does this do"},
	{"点击「扫描曲库」载入音乐后，这里会显示专辑网格", "After clicking \"Scan library\" to load music, an album grid appears here"},
	{"点击「扫描曲库」载入音乐后，这里会显示艺术家列表", "After clicking \"Scan library\" to load music, an artist list appears here"},
	{"点击右上角「扫描曲库」选择音乐文件夹，即可载入真实歌曲", "Click \"Scan library\" at the top-right to choose a music folder and load real songs"},
	{"点击最近播放的一行即可立即播放", "Click a recently played row to play it immediately"},
	{"点击歌词行可跳转到对应时间", "Click a lyric line to jump to its time"},
	{"点击色块打开拾色器，拖动即时生效", "Click a swatch to open the color picker; dragging applies immediately"},
	{"爵士", "Jazz"},
	{"生成试听 WAV", "Generate preview WAV"},
	{"电子", "Electronic"},
	{"电平", "Level"},
	{"白噪音计划", "White Noise Project"},
	{"睡眠定时已关闭", "Sleep timer off"},
	{"睡眠定时已开启：", "Sleep timer on: "},
	{"睡眠定时（到点淡出并暂停）", "Sleep timer (fade out and pause)"},
	{"睡眠定时：已暂停播放", "Sleep timer: playback paused"},
	{"确定删除歌单「", "Delete playlist \""},
	{"确定清空曲库？将移除全部 ", "Clear the library? This removes all "},
	{"示例曲目「", "Sample track \""},
	{"移除", "Remove"},
	{"立体声", "Stereo"},
	{"精确匹配", "Exact match"},
	{"系统文件夹对话框不可用", "System folder dialog unavailable"},
	{"系统文件对话框不可用", "System file dialog unavailable"},
	{"继续上次的聆听，或从曲库中挑一张专辑", "Continue where you left off, or pick an album from your library"},
	{"缺失", "Missing"},
	{"耗时 ", "Took "},
	{"自研算法合成零运行时依赖，参数直接作用于播放。", "In-house synthesis with zero runtime dependencies; parameters affect playback directly."},
	{"艺术家", "Artists"},
	{"落日", "Sunset"},
	{"落日漫游", "Sunset Wander"},
	{"衰减", "Decay"},
	{"设置", "Settings"},
	{"设计稿：主页 / 全屏播放 / 设置（2026-11-05）", "Design: Home / Full-screen player / Settings (2026-11-05)"},
	{"试听已生成：", "Preview generated: "},
	{"试听生成失败，请检查 out/midi-tune 目录", "Preview generation failed; check the out/midi-tune folder"},
	{"试用未能启用，本次使用默认 2 帧。", "Trial could not be enabled; using the default 2 frames this run."},
	{"详情页在 M3 接入", "Details page in M3 integration"},
	{"调整歌单顺序", "Reorder playlist"},
	{"调整队列顺序", "Reorder queue"},
	{"谐波数", "Harmonics"},
	{"起音", "Attack"},
	{"输入新的名称：", "Enter a new name:"},
	{"输入歌单名称：", "Enter playlist name:"},
	{"返回主界面", "Back to main"},
	{"还没有歌单", "No playlists yet"},
	{"还没有音乐。点击右上角「扫描曲库」，选择你的音乐文件夹即可载入真实曲库。", "No music yet. Click \"Scan library\" at the top-right to choose your music folder and load a real library."},
	{"这个歌单已经是空的", "This playlist is already empty"},
	{"这个歌单还没有歌曲", "This playlist has no songs yet"},
	{"这张专辑已经不在曲库里了", "This album is no longer in the library"},
	{"这张专辑没有曲目", "This album has no tracks"},
	{"退出", "Exit"},
	{"选择一首歌曲开始", "Select a song to begin"},
	{"选择音乐文件夹", "Choose music folder"},
	{"配色主题", "Color theme"},
	{"配色主题：", "Color theme: "},
	{"释放", "Release"},
	{"重启生效；减少在途帧可降低延迟，也可能降低高负载下的帧率。", "Takes effect after restart; fewer in-flight frames reduce latency but may lower FPS under load."},
	{"重命名", "Rename"},
	{"重命名失败：名称为空或歌单不存在", "Rename failed: empty name or playlist not found"},
	{"重命名歌单", "Rename playlist"},
	{"重新定位", "Relocate"},
	{"重新定位…", "Relocate..."},
	{"重新定位失败：", "Relocation failed: "},
	{"重新定位：", "Relocated: "},
	{"重试扫描", "Retry scan"},
	{"错误：", "Error: "},
	{"队列", "Queue"},
	{"队列为空", "Queue is empty"},
	{"队列为空，没有可保存的曲目", "Queue is empty; nothing to save"},
	{"阴影垂直偏移", "Shadow vertical offset"},
	{"阴影水平偏移", "Shadow horizontal offset"},
	{"阴影颜色", "Shadow color"},
	{"降低界面延迟（1 帧在途，试用）", "Reduce UI latency (1 in-flight frame, trial)"},
	{"随机播放：关", "Shuffle: Off"},
	{"随机播放：开（一轮不重复）", "Shuffle: On (no repeats per cycle)"},
	{"霓虹", "Neon"},
	{"霓虹夜航", "Neon Night Flight"},
	{"静默序曲", "Silent Overture"},
	{"音乐", "Music"},
	{"音乐 — 本地音乐播放器", "Music — Local Music Player"},
	{"音乐库", "Music Library"},
	{"音量 ", "Volume "},
	{"音频文件", "Audio files"},
	{"音频设备初始化失败：", "Audio device initialization failed: "},
	{"频谱样式：中央对称", "Spectrum style: Centered"},
	{"频谱样式：线性", "Spectrum style: Linear"},
	{"频谱配色：主题渐变", "Spectrum colors: Theme gradient"},
	{"频谱配色：流光变换", "Spectrum colors: Flowing"},
	{"颤音深度", "Tremolo depth"},
	{"颤音速率", "Tremolo rate"},
	{"首页", "Home"},
	{"（M3/M4 接入）", "(M3/M4 integration)"},
	{"（全部未变化，已复用）", "(all unchanged, reused)"},
	{"（另有 ", "(plus "},
	{"（搜索「", "(search \""},
	{"（新增 ", "(added "},
	{"（相对 ", "(relative "},
	{"（相对路径，可整包搬移）", "(relative path, portable as a whole)"},
	{"（绝对路径，换机器需重新定位）", "(absolute path, needs relocation on another machine)"},
	{"，合并 ", ", merged "},
	{"，已显示前 ", ", showing first "},
	{"，点击查看曲目", ", click to view tracks"},
	{"，跳过 ", ", skipped "},
};

} // namespace

Language language_from_string(const std::string& s)
{
	return s == "en" ? Language::English : Language::Chinese;
}

const char* language_code(Language lang)
{
	return lang == Language::English ? "en" : "zh";
}

Language current()
{
	return g_language;
}

void set_current(Language lang)
{
	g_language = lang;
}

void install(vgui_context* ctx)
{
	g_ctx = ctx;
	if (!ctx)
		return;
	for (const auto& e : kEntries)
		vgui_context_set_string(ctx, "en", e.zh, e.en);
}

void set_global_context(vgui_context* ctx)
{
	g_ctx = ctx;
}

const char* tg(const char* key)
{
	return tr(g_ctx, key);
}

void apply(vgui_context* ctx, Language lang)
{
	g_language = lang;
	if (!ctx)
		return;
	// 中文模式传空串：vgui_translate 直接返回 key（中文原文）。
	vgui_context_set_language(ctx, lang == Language::English ? "en" : "");
}

const char* tr(vgui_context* ctx, const char* key)
{
	if (!ctx || !key)
		return key ? key : "";
	return vgui_context_translate(ctx, key);
}

std::string trf(vgui_context* ctx, const char* fmt, ...)
{
	if (!fmt)
		return {};
	const char* localized = tr(ctx, fmt);
	va_list args;
	va_start(args, fmt);
	va_list args2;
	va_copy(args2, args);
	int n = std::vsnprintf(nullptr, 0, localized, args);
	va_end(args);
	std::string out;
	if (n > 0)
	{
		out.resize(static_cast<std::size_t>(n) + 1);
		std::vsnprintf(out.data(), out.size(), localized, args2);
		out.resize(static_cast<std::size_t>(n));
	}
	va_end(args2);
	return out;
}

std::string tgf(const char* fmt, ...)
{
	if (!fmt)
		return {};
	const char* localized = tg(fmt);
	va_list args;
	va_start(args, fmt);
	va_list args2;
	va_copy(args2, args);
	int n = std::vsnprintf(nullptr, 0, localized, args);
	va_end(args);
	std::string out;
	if (n > 0)
	{
		out.resize(static_cast<std::size_t>(n) + 1);
		std::vsnprintf(out.data(), out.size(), localized, args2);
		out.resize(static_cast<std::size_t>(n));
	}
	va_end(args2);
	return out;
}

std::size_t entry_count()
{
	return sizeof(kEntries) / sizeof(kEntries[0]);
}

} // namespace music::i18n
