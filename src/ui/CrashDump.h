#pragma once

// M7：崩溃转储。进程启动时安装一次；未处理 SEH 异常与 std::terminate
// 触发时把 minidump 写到 %APPDATA%\music\MusicPlayer\dumps\
// music-<日期时间>.dmp（便携模式目录不可写时退回 %TEMP%）。

namespace music::diag {

void install_crash_dump();

} // namespace music::diag
