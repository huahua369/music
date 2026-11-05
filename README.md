# music

Windows 本地音乐播放器（开发中）。技术栈：C++23、SDL3、vgui（自研 GUI 库）。

当前已完成窗口宿主与音频内核：可打开本地 WAV / MP3 / FLAC 文件，播放/暂停、拖动进度、调节音量。曲库、歌单与元数据尚未接入。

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

- `Ctrl+O`：打开音频文件
- `Ctrl+Q`：退出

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

## 依赖说明

- 依赖清单位于 `vcpkg.json`，使用 baseline `45f9f39362a4c52e2b1fbe57b7e649db7f3d96d4`。
- `CMakePresets.json` 通过 `VCPKG_ROOT` 使用 vcpkg 工具链，triplet 为 `x64-windows-static`。
- 解码使用 `dr_wav` / `dr_mp3` / `dr_flac`（vcpkg 的 `drlibs`，header-only）。
- vgui 的 samples、editor kit、chart 和 install 在子目录集成时关闭，以缩短构建时间。
- 构建时会把 vcpkg 的 fontconfig 配置复制到 `out/bin/x64d/fonts/`，程序启动时通过 `FONTCONFIG_FILE` 指向它。

完整产品与技术规划见 [`docs/player-plan.md`](docs/player-plan.md)。
