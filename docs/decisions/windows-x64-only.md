# 平台范围：仅支持 Windows x64

2026-12-08 · 用户决定：放弃 x86 验证，music 只需要 x64。

## 决定

- 唯一支持、回归验收和发布目标是 **Windows 10/11 x64（AMD64，现有 MSVC ABI 工具链）**。主程序使用 `x64-debug`、`x64-release`；MIDI 原型、运行 DLL 与对应源码重建也只验证 x64。不再构建或发布 x86，不新增 ARM64/ARM64EC 目标。现有非 Windows 实验预设仍可供开发探索，不纳入支持矩阵。
- Windows 配置按 **编译器实际目标**判断，不把 Windows API 的 `WIN32` 标识、宿主架构、预设名或 64 位指针宽度当作 x64 的证据。主项目在 `project()` 识别 C/C++ 编译器之后、生成项目目标之前拒绝非 x64；这不承诺早于工具链初始化。独立 MIDI 原型同样检查其 C++ 编译器目标。错架构 DLL 作为 x64 降级负控可继续使用现有夹具；这不构建或验证 x86 版。
- 发布时只从已成功重新配置并构建的 `x64-release` 打包；任一步失败即停止。显式指向该构建树的 CPack 配置，解压实际 ZIP 核对 `music.exe` 为 PE AMD64（`0x8664`）。旧 x86 产物、缓存和完成记录留作历史，不作打包输入，不是待补验收。
- MIDI 现行清单和看板移除 x86 项；默认音色、运行库对应源码、干净 Windows x64 离线验证及原 `<150 ms` 冷首播、`<100 ms` 未准备精确跳转门槛仍在。

## 理由、备选与复核

此前仓库有 x86 预设与研究验证，但正式便携 ZIP 已按 x64 命名；用户明确不需要继续支持第二套 Windows 架构。只删预设仍允许直接配置；只查指针宽度会把 ARM64 误作 AMD64。不采用这两种做法。独立复核指出，旧构建树的 `CPackConfig.cmake` 可绕过新配置检查并错标 ZIP，且失败的重建可以留下旧 EXE；发布流程因此显式使用 x64 配置、检查退出码并复查包内二进制，不删除旧树。复核也指出直接配置可能先触发 vcpkg 初始化，已把架构检查的时点写清。

2026-12-08 对照本机 Visual Studio CMake `4.3.1-msvc1` 与仓库最低 [CMake 3.24.0 架构识别源码](https://github.com/Kitware/CMake/blob/v3.24.0/Modules/CMakePlatformId.h.in)，核对了 [CMake 4.3 编译器架构 ID](https://cmake.org/cmake/help/v4.3/variable/CMAKE_LANG_COMPILER_ARCHITECTURE_ID.html)、[微软 MSVC 架构宏](https://learn.microsoft.com/en-us/cpp/preprocessor/predefined-macros?view=msvc-170)、[CPack 配置选择](https://cmake.org/cmake/help/v4.3/manual/cpack.1.html)及 [PE 机器类型](https://learn.microsoft.com/en-us/windows/win32/debug/pe-format#machine-types)。

## 验收

- Windows 只列出 x64 的 Debug / Release 配置与构建预设，旧 x86 预设请求直接失败；二者在 x64 工具链均能配置并构建，独立 x64 MIDI 原型能安装并运行。
- x64 最小安装树在异工作目录正常播放，缺件/错架构时 WAV 仍能播；正式便携 ZIP 必须核对包内 PE，而非仅看包名。MIDI 的正式离线发布另按现有验收执行。
