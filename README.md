# music

Windows 本地音乐播放器（开发中）。技术栈：C++23、SDL3、vgui（自研 GUI 库）。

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

首次配置会由 vcpkg manifest 自动安装 `sdl3[vulkan]`、`harfbuzz[icu]`、`fontconfig`、`vulkan` 等依赖，安装目录为 `out/vcpkg_installed`。

运行：

```powershell
.\out\bin\x64d\music.exe
```

会打开一个 vgui 窗口，显示占位主界面（顶栏、侧边栏、空曲库卡片与底部播放栏）。

冒烟测试（渲染指定帧数后自动退出，便于命令行验证窗口与 GPU 链路）：

```powershell
.\out\bin\x64d\music.exe --smoke-test
.\out\bin\x64d\music.exe --smoke-test --frames 10
```

控制台会输出版本信息，例如：

```text
music player bootstrap
SDL3 3.4.14
vgui 0.3.0
```

## 依赖说明

- 依赖清单位于 `vcpkg.json`，使用 baseline `45f9f39362a4c52e2b1fbe57b7e649db7f3d96d4`。
- `CMakePresets.json` 通过 `VCPKG_ROOT` 使用 vcpkg 工具链，triplet 为 `x64-windows-static`。
- vgui 的 samples、editor kit、chart 和 install 在子目录集成时关闭，以缩短构建时间。
- 构建时会把 vcpkg 的 fontconfig 配置复制到 `out/bin/x64d/fonts/`，程序启动时通过 `FONTCONFIG_FILE` 指向它。

完整产品与技术规划见 [`docs/player-plan.md`](docs/player-plan.md)。
