# music

Windows 本地音乐播放器（开发中）。技术栈：C++23、SDL3、vgui（自研 GUI 库）。

当前已完成窗口宿主、音频内核、M2 主界面与 M3 曲库（扫描 + JSON 持久化 + 真实标签 + 封面缓存）：七页导航（首页 / 歌曲 / 专辑 / 艺术家 / 歌单 / 队列 / 设置）、三段式播放栏、曲目右键菜单、明暗主题切换、键盘快捷键，可打开本地 WAV / MP3 / FLAC / OGG Vorbis 文件并播放、拖动进度、调节音量。M3 顶栏「扫描曲库」选择文件夹后，后台线程递归扫描，用 **TagLib** 读取真实标签（标题 / 艺术家 / 专辑 / 专辑艺术家 / 流派 / 年份 / 音轨号 / 碟号 / 时长 / 比特率），文件名启发式只补标签缺失的字段；歌曲/首页/专辑/艺术家页展示真实曲目，双击或右键菜单可播放。扫描结果按 `path + size + mtime` 增量更新并**持久化到 JSON 文件**，重启自动恢复。

**封面**：TagLib 的 `complexProperties("PICTURE")` 统一提取内嵌图片（ID3v2 APIC / FLAC Picture / Vorbis METADATA_BLOCK_PICTURE / MP4 covr），无内嵌时回退同目录 `cover.jpg` / `folder.jpg` 等；解码后居中裁成正方形、缩放到 256×256 PNG 写入磁盘缓存。首页与专辑页的专辑卡、底部播放栏都显示真实封面，无封面时回退到标题哈希底色 + ♪ 占位。

Opus 解码（需联网安装 `opusfile`）、搜索分组/防抖、扫描线程池、歌单与播放历史仍在后续里程碑。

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

首次配置会由 vcpkg manifest 自动安装 `sdl3[vulkan]`、`drlibs`、`stb`、`taglib`、`nlohmann-json`、`harfbuzz[icu]`、`fontconfig`、`vulkan` 等依赖，安装目录为 `out/vcpkg_installed`。`taglib` 已通过 `overrides` 锁定到本机缓存中的 2.0，离线即可安装。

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

当前支持 WAV、MP3、FLAC 与 OGG Vorbis（`.ogg` / `.oga`）。列表标题优先取音频标签，无标签时回退文件名；音量、位置与播放状态由底部播放栏实时显示。

## 曲库数据与持久化

曲库不依赖数据库服务，全部保存在一个 JSON 文件中（使用 vcpkg 的 `nlohmann-json`，header-only）：

- 默认路径：`%APPDATA%\music\MusicPlayer\library.json`（由 `SDL_GetPrefPath` 创建）。
- 便携模式：在程序目录放一个空的 `portable.flag`，数据改放 `.\data\library.json`。
- 内容：`schema_version`、`saved_at`、`folders[]`、`tracks[]`；每首曲目含路径、标题、艺术家、专辑、专辑艺术家、流派、年份、音轨号、碟号、时长、`cover`、采样率、声道、比特率、文件大小、mtime 等字段。中文按 UTF-8 原样保存。
- 封面缓存在 JSON 同级的 `covers/`：文件名是 `path + size + mtime` 的 FNV-1a 哈希（纯 ASCII），`tracks[].cover` 只存文件名而非绝对路径，方便整包迁移；文件变化会自动产生新 key。无封面写同名 `.none` 哨兵，避免每次扫描重复解析标签。专辑封面取该专辑内第一首带封面的曲目。
- 元数据由 TagLib 读取（ID3 / Vorbis Comment / RIFF INFO / FLAC 等），标签缺失的字段由文件名启发式补齐；时长等信息缺失时再由解码器兜底。
- 写入采用「临时文件 → `.bak` 备份 → 原子替换」；主文件损坏时启动会自动回退到 `.bak`。
- 增量判断按 `路径 + 文件大小 + mtime`：未变化文件直接复用旧记录、跳过解码；目录临时不可达（如移动硬盘断开）时保留记录并标记 `missing`，不会误清空曲库。
- 设置页「曲库」区块可查看曲目数、目录数与数据文件位置。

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

无头曲库持久化自测（扫描 → 写 JSON → 重启回读 → 增量扫描 → 目录不可达保护）：

```powershell
.\out\bin\x64d\music.exe --library-test .\out
```

测试产物为 `out/library-test.json`（含 `.bak` 备份）与 `out/covers/`，退出码 0 表示全部校验通过。自测会打印每首曲目的时长、年份、音轨号、碟号、比特率与专辑艺术家，并校验：所有曲目都有时长与音频参数；带封面的曲目都能读回 256×256 缩略图且 JSON 往返不丢；二次增量扫描不重复生成封面；中文文件名的同目录 `cover.png` 回退能正确提取与解码。

带中文标签的多格式样本在 `out/tag-samples/`（由 ffmpeg 生成，覆盖 MP3 / FLAC / OGG / WAV），用于验证标签读取与中文路径播放。其中 MP3 / FLAC 带内嵌封面（`out/cover-source.png` 生成的彩条图）；本机 ffmpeg 构建不支持 OGG 封面流，OGG / WAV 保持无封面，用于验证无封面哨兵与占位回退：

```powershell
.\out\bin\x64d\music.exe --library-test .\out\tag-samples
$env:SDL_AUDIODRIVER = 'dummy'
.\out\bin\x64d\music.exe --audio-test .\out\tag-samples\中文 OGG.ogg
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
- 解码使用 `dr_wav` / `dr_mp3` / `dr_flac`（vcpkg 的 `drlibs`，header-only）与 `stb_vorbis`（vcpkg 的 `stb`，OGG Vorbis，流式 `FILE*` 读取，Windows 中文路径走 `_wfopen`）。
- 音频标签使用 vcpkg 的 `TagLib::tag`。`vcpkg.json` 通过 `overrides` 把 taglib 锁在 **2.0**：该版本在本机 vcpkg 缓存中已有源码与二进制，可完全离线安装；baseline 默认的 2.3.1 需要联网下载源码。静态链接的 TagLib 为 LGPL-2.1/MPL，若将来闭源分发需评估改为动态链接。
- 曲库持久化使用 vcpkg 的 `nlohmann-json`（单个 JSON 文件，原子写入 + `.bak` 备份），不依赖 SQLite。
- 封面使用 vcpkg `stb` 端口的 `stb_image` / `stb_image_resize2` / `stb_image_write`，实现集中在 `src/library/CoverArt.cpp` 单个编译单元，并用 `STB_IMAGE_STATIC` 等宏改为内部链接——vgui 依赖的 `libovg` 已展开过 `stb_image_write`，否则会出现 LNK2005 重复符号。所有图片读写走内存 + `std::filesystem::path`，中文目录安全。
- vgui 的 samples、editor kit、chart 和 install 在子目录集成时关闭，以缩短构建时间。
- 构建时会把 vcpkg 的 fontconfig 配置复制到 `out/bin/x64d/fonts/`，程序启动时通过 `FONTCONFIG_FILE` 指向它。

完整产品与技术规划见 [`docs/player-plan.md`](docs/player-plan.md)。
