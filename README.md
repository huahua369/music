# music

Windows 本地音乐播放器（开发中）。技术栈：C++23、SDL3、vgui（自研 GUI 库）。

当前已完成窗口宿主、音频内核与 M2 主界面：七页导航（首页 / 歌曲 / 专辑 / 艺术家 / 歌单 / 队列 / 设置）、三段式播放栏、曲目右键菜单、明暗主题切换、键盘快捷键，可打开本地 WAV / MP3 / FLAC 文件并播放、拖动进度、调节音量。曲库、歌单与元数据尚未接入（M3/M4）。

## 环境要求

- Windows 10/11
- Visual Studio 2022/2026，安装“使用 C++ 的桌面开发”
- CMake 3.24+
- Ninja
- vcpkg，并设置环境变量 `VCPKG_ROOT`

## 初始化

```powershell
git submodule update --init --recursive
```

vgui 位于 `third_party/vgui`，其嵌套子模块 `third_party/ovg` 也会一并拉取。

## 构建

在 Visual Studio 开发者命令提示符中执行：

```powershell
cmake --preset x64-debug
cmake --build --preset x64-debug
```

首次配置会由 vcpkg manifest 自动安装 `sdl3[vulkan]`、`drlibs`、`harfbuzz[icu]`、`fontconfig`、`vulkan` 等依赖，安装目录为 `out/vcpkg_installed`。

运行：

```powershell
.\out\bin\x64d\music.exe
```

主界面右上角的“打开音频”或播放栏的“播放”会打开系统文件对话框；也可以直接指定文件启动：

```powershell
.\out\bin\x64d\music.exe --open .\out\test-tone.wav
```

快捷键：

- `Space`：播放 / 暂停
- `←` / `→`：后退 / 前进 5 秒
- `Ctrl+←` / `Ctrl+→`：上一首 / 下一首
- `↑` / `↓`：音量 ±5%
- `M`：静音 / 恢复
- `Ctrl+O`：打开音频文件
- `Ctrl+F`：聚焦搜索框
- `Ctrl+L`：跳到队列页并定位当前播放
- `Ctrl+T`：切换暗色 / 亮色主题
- `Ctrl+Q`：退出
- `Esc`：清空搜索 / 取消列表选择

曲目列表支持右键菜单：播放、下一首播放、添加到队列、从队列移除、复制文件路径、歌曲信息。队列行带真实文件路径，示例歌曲行只启用「歌曲信息」。

当前支持 WAV、MP3、FLAC。标题暂时显示文件名（不含扩展名），音量、位置与播放状态由底部播放栏实时显示。

## 测试

窗口/GPU 冒烟测试（渲染指定帧数后自动退出）：

```powershell
.\out\bin\x64d\music.exe --smoke-test
.\out\bin\x64d\music.exe --smoke-test --frames 10
```

界面 + 音频联调（`out/test-tone.wav` 可自行用 ffmpeg 生成）：

```powershell
$env:SDL_AUDIODRIVER = 'dummy'
.\out\bin\x64d\music.exe --smoke-test --frames 180 --open .\out\test-tone.wav
```

无窗口音频内核测试（播放 → 暂停 → seek → 停止）：

```powershell
$env:SDL_AUDIODRIVER = 'dummy'
.\out\bin\x64d\music.exe --audio-test .\out\test-tone.wav
```

注意在 PowerShell 中单独设置 `SDL_AUDIODRIVER`。`cmd` 的 `set X=y &` 会把尾随空格带进变量，SDL 会报 `Audio target 'dummy ' not available`。

控制台会输出版本信息与测试结果，例如：

```text
music player bootstrap
SDL3 3.4.14
vgui 0.3.0
[audio-test] duration=3000 ms, title=test-tone
[audio-test] 播放位置 683 ms
[audio-test] 暂停位置 704 -> 704 ms
[audio-test] seek 1500 ms -> 当前位置 2076 ms
[audio-test] ok
```

## 图标

窗口 / 任务栏图标与 exe 的 PE 资源图标都由 `src/ui/AppIcon.h` 程序化绘制（蓝底圆角渐变 + 白色双八分音符），不依赖外部素材：

- 运行时：`VguiHost.cpp` 调用 `render_app_icon()` 生成 256px 位图，`SDL_SetWindowIcon`。
- 可执行文件：`assets/app.rc` 引用 `assets/icons/app.ico`，编译时由 RC 打进 exe。

修改图标绘制后重新生成 `.ico`：

```powershell
cmake --build out/build/x64-debug --target music_icon_tool
.\out\bin\x64d\music_icon_tool.exe assets\icons\app.ico
```

## 依赖说明

- 依赖清单位于 `vcpkg.json`，使用 baseline `45f9f39362a4c52e2b1fbe57b7e649db7f3d96d4`。
- `CMakePresets.json` 通过 `VCPKG_ROOT` 使用 vcpkg 工具链，triplet 为 `x64-windows-static`。
- 解码使用 `dr_wav` / `dr_mp3` / `dr_flac`（vcpkg 的 `drlibs`，header-only）。
- vgui 的 samples、editor kit、chart 和 install 在子目录集成时关闭，以缩短构建时间。
- 构建时会把 vcpkg 的 fontconfig 配置复制到 `out/bin/x64d/fonts/`，程序启动时通过 `FONTCONFIG_FILE` 指向它。

完整产品与技术规划见 [`docs/player-plan.md`](docs/player-plan.md)。
