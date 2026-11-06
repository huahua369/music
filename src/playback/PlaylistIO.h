#pragma once

// M3U / M3U8 播放列表读写。
//
// 只处理「路径清单」这一件事：读出来的路径统一成 UTF-8 绝对路径，写出去的
// 文件带 BOM + #EXTM3U 头，其它播放器也能认。解析时忽略 #EXTINF 等扩展行，
// 标题仍以曲库元数据为准。

#include <filesystem>
#include <string>
#include <vector>

namespace music::playback {

struct M3uResult {
	std::vector<std::string> paths;  // UTF-8 绝对路径，保持文件里的顺序
	int total = 0;                   // 文件里的路径条目数
	int missing = 0;                 // 指向的文件不存在/不是文件
	int duplicates = 0;              // 解析阶段合并掉的重复路径
	std::string error;               // 非空表示整体失败（打不开 / 不是文本）
};

// 读取 .m3u / .m3u8。相对路径按播放列表所在目录解析；
// 非 UTF-8（常见于 Windows 下存成 ANSI/GBK 的 .m3u）会尝试按本地代码页转换。
M3uResult read_m3u8(const std::filesystem::path& file);

// 导出的单条记录。title / duration_ms 只影响 #EXTINF 注释（给其它播放器看），
// 读回来时仍然以曲库元数据为准。
struct M3uEntry {
	std::string path;          // UTF-8，绝对或相对都能写
	std::string title;         // 为空时从文件名推导
	double duration_ms = -1;   // <0 写 -1（未知）
};

// 写入结果的统计，用来在界面上说清「这份列表换机器还能不能用」。
struct M3uWriteStats {
	int written = 0;    // 实际写出的条目数
	int relative = 0;   // 其中写成相对路径的
	int absolute = 0;   // 其中只能写绝对路径的（跨盘 / 不在同一目录树）
};

// 写入 UTF-8 + BOM 的 .m3u8。entries 为空时仍然写出一个只有头部的文件。
//
// relative=true 时，「与播放列表在同一目录树内」的曲目写成相对路径（分隔符
// 统一为 /），整包搬走或换机器仍能定位；不在同一棵树内（含跨盘）的退回绝对
// 路径，避免写出一长串 ../.. 反而更难用。
bool write_m3u8(const std::filesystem::path& file,
	const std::vector<M3uEntry>& entries, std::string* error,
	bool relative = true, M3uWriteStats* stats = nullptr);

// 只要路径的便捷重载。
bool write_m3u8(const std::filesystem::path& file,
	const std::vector<std::string>& paths, std::string* error,
	bool relative = true, M3uWriteStats* stats = nullptr);

} // namespace music::playback
