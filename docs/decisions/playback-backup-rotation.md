# 播放数据：保留最后一份可恢复的备份

2026-12-04。续接 [单帧试用验收](gpu-frame-trial.md) 发现的独立风险。范围是 `PlaybackStore` 的 `playback.json` 与 `.bak`，不改曲库 `library.json`、读盘兼容及 JSON schema；从 `.bak` 读取不授权单帧试用。

## 约定

- 继续将新数据写入同目录 `.tmp` 并用 `std::filesystem::rename` 替换主文件。主文件替换后，才把旧主文件的合格副本用同卷 `rename` 发布为 `.bak`；两步都不先删目标。主替换失败保留原主与原 `.bak`；备份失败不妨碍主保存，不降低手头已有的备份。
- 以前台保存时读到的旧主文件为准，不以启动时的加载状态猜测。先拷贝到本次排他创建的同目录临时目录，用现有完整 JSON 对象读取器校验**拟发布的副本**。轮换接受缺失 schema（旧版）或原始整数 0 / 当前版本；`playlists`、`history`、`session` 若存在，必须分别是数组、数组和对象。拒绝坏 JSON、根类型错误、坏 schema、外层字段类型错误。缺少旧字段不影响兼容。它不是逐曲数据修复或强制恢复 `.bak` 的新加载政策，语义上可读但内容已被人为删改的配置仍按原规则读取。
- 可读主文件声明更高的整数 schema 时拒绝覆盖，即使无法暂存备份也直接读主文件检查。版本比较不先窄化为 `int`。尾随垃圾（如 NUL）沿用单帧试用阶段已有的完整文件校验，不是合法对象的一部分；尾随 JSON 空白仍合法。
- 临时名只用于尝试创建，`create_directory` 确认归属才写；撞名跳过备份，清理只删本次副本及空目录，不扫描临时文件或递归删除。只有备份准备和轮换的异常被视为尽力而为，不能将已经成功保存的主文件报告为失败。两个文件不是跨文件事务；异常退出可能留下孤立的暂存目录，不将其读取为恢复数据，不承诺物理断电持久性或同时运行的外部写者协调。

## 理由与来源

旧流程删除备份后直接复制主文件，无法在读取坏主、写入部分数据、主替换失败时保留上一份好备份。只看 `load()` 的布尔值也检测不到运行中主文件损坏，并且校验路径后再复制会改变实际被验证的字节。没有为备份引入新依赖或持久格式。

2026-12-04 核对 [C++ `rename`](https://eel.is/c++draft/fs.op.rename)、[C++ `copy_file`](https://eel.is/c++draft/fs.op.copy.file)、[Microsoft 文件系统函数](https://learn.microsoft.com/en-us/cpp/standard-library/filesystem-functions?view=msvc-170)、[MoveFileExW](https://learn.microsoft.com/en-us/windows/win32/api/winbase/nf-winbase-movefileexw) 及本机 MSVC 14.52.37025 `crt/src/stl/filesystem.cpp`：Windows 的 `rename` 走 `MOVEFILE_REPLACE_EXISTING`，无需先删目标。SDL 已固定为 3.4.14，使用 [SDL_GetTicksNS](https://wiki.libsdl.org/SDL3/SDL_GetTicksNS) 生成候选名，不假设时钟等于全局唯一性。

草案复核采纳：严格区分备份可轮换与启动宽容解析；保留缺失的老字段；备份准备失败不影响主结果；单独锁主暂存文件和备份目标（避免故障互相掩盖），补有效旧主的发布顺序负控。

实现复核发现：旧程序可拒读更高版本，但此前保存仍会覆盖原主文件；一旦不再轮换高版本文件，原字节连 `.bak` 也不会留下。修复为替换前拒绝写入，并用跨 32 位宽度的版本号和主/备两份字节比较覆盖。

## 验收

- 先用原实现复现：有效 `.bak` 恢复后只锁 `.tmp`，保存返回失败，备份被坏主覆盖，新的 `PlaybackStore` 不能恢复。修正后原主及 `.bak` 字节保持不变，新的实例仍能恢复歌单/历史。
- 修复坏主成功后备份不变；下次主文件正常保存时轮换为上一份合格主文件。有效旧主的替换失败不提前轮换。锁住 `.bak` 不妨碍主成功落盘，备份保持原字节。覆盖缺失主文件、完整 JSON 但不合格的备份候选；x64/x86 Release 通过播放数据和播放器回归。

## 本机结果（2026-12-04）

- Windows x64 Release 的修复前负控：只锁 `.tmp`，主替换失败后备份已被覆盖，新的 `PlaybackStore` 无法恢复；成功保存时也错误地把坏主轮换成备份。对应断言在修复后变绿。
- 最终 x64 / x86 Release 各通过 `--store-test`、`--lyrics-test`、`--waveform-test`、`--spectrum-test`、`--crossfade-test`、`--gapless-test`；故障自测未留下备份暂存目录。新版保护以 2、4294967297、UINT64_MAX 实测拒读与拒写，主、备都字节不变；无法暂存时直接读取新版的分支经源码复核，未注入单独的暂存故障。测试文件隔离，未访问真实播放数据。
- 同类的曲库写入风险已在后续的[曲库备份轮换](library-backup-rotation.md)单独处理；播放数据授权、加载与主文件暂存约定不变。
