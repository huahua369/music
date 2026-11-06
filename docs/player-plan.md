# 音乐播放器功能规划（v1）

> 目标平台：Windows 10/11 桌面端  
> 技术约束：C++23 + SDL3 + vgui（自研 GUI 库，git 子模块）  
> 定位：离线优先、面向本地大曲库的完整音乐播放器

---

## 1. 产品目标

### 1.1 核心目标

- **播放稳定**：常见本地格式即点即播，seek 准确，切换歌曲无爆音。
- **曲库好用**：自动扫描、元数据与封面、快速搜索、专辑/艺术家浏览。
- **操作顺手**：队列、歌单、播放模式、快捷键、拖拽、系统媒体键。
- **界面精致**：基于 vgui 的保留模式界面，支持高 DPI、暗色/亮色主题、流畅动画。
- **大曲库不卡**：10 万首歌曲下列表滚动、搜索、扫描保持可用。

### 1.2 非目标（v1 不做）

- 在线流媒体、账号体系、云同步。
- 移动端、macOS/Linux（代码尽量可移植，但只验收 Windows）。
- 在线歌词、歌曲下载、社交/分享。
- 插件系统、脚本系统。
- 专业音频编辑、标签批量重写（基础标签编辑放 P2）。

### 1.3 成功标准

| 指标 | 目标 |
| --- | --- |
| 冷启动 | < 1.5 秒进入可交互主界面 |
| 播放启动延迟 | 本地文件 < 150 ms |
| Seek 响应 | 松开进度条后 < 100 ms 恢复播放 |
| 列表滚动 | 10 万首曲库下稳定 60 FPS |
| 搜索响应 | 10 万首曲库，输入后 < 100 ms 出结果 |
| 长时间播放 | 连续 8 小时无崩溃、无明显内存增长、无爆音 |
| 音频线程 | 回调中无内存分配、无锁等待、无日志 IO |

---

## 2. 用户场景

1. **日常听歌**：打开应用 → 继续上次播放 → 切歌/调音量 → 最小化到托盘。
2. **整理曲库**：添加音乐文件夹 → 后台扫描 → 按专辑/艺术家浏览 → 修正缺失封面。
3. **按心情播放**：搜索歌曲 → 加入队列 → 随机播放 → 收藏到歌单。
4. **深度聆听**：全屏播放页 → 看歌词/频谱 → 调均衡器 → 睡眠定时。
5. **外部触发**：资源管理器拖入文件/文件夹；键盘媒体键控制；双击关联文件启动。

---

## 3. 功能清单与优先级

优先级定义：

- **P0**：v1 必须完成，否则不能发布。
- **P1**：v1 尽量完成，允许在首个补丁版本补齐。
- **P2**：后续增强，不阻塞 v1。

### 3.1 播放核心

| 功能 | 优先级 | 说明 |
| --- | --- | --- |
| 格式支持 | P0 | MP3、FLAC、WAV、OGG Vorbis（已落地）、Opus（待 opusfile 依赖） |
| 格式扩展 | P1 | M4A/AAC（Windows Media Foundation）、AIFF |
| 基本控制 | P0 | 播放/暂停/停止、上一首/下一首、进度拖动、音量/静音 |
| 播放模式 | P0 | 顺序、列表循环、单曲循环、随机 |
| 输出设备 | P1 | 枚举/切换音频设备，热插拔处理 |
| 无缝播放 | P1 | 专辑内 gapless，处理 MP3 编码延迟与 padding |
| 淡入淡出 | P1 | 暂停淡出、切歌淡入；交叉淡化 0–12 秒可配置 |
| ReplayGain | P1 | 音轨/专辑增益，防削波 |
| 播放速度 | P2 | 0.5x–2.0x，保持音高 |
| A-B 循环 | P2 | 学习/练习场景 |
| 睡眠定时 | P1 | 到时淡出并暂停/退出 |
| 输出信息 | P2 | 采样率、位深、码率、声道展示 |

**验收**：连续播放 100 次切歌无爆音；seek 到任意位置后时间显示与音频一致；设备切换后自动恢复播放。

### 3.2 曲库与元数据

| 功能 | 优先级 | 说明 |
| --- | --- | --- |
| 添加/移除音乐文件夹 | P0 | 支持多个根目录，递归扫描 |
| 全量/增量扫描 | P0 | 按路径 + 文件大小 + mtime 判断变化 |
| 元数据读取 | P0 | 标题、艺术家、专辑、专辑艺术家、音轨号、碟号、年份、流派、时长 |
| 内嵌封面 | P0 | ID3 APIC、FLAC Picture、MP4 covr / Vorbis Picture；回退到 `folder.jpg` / `cover.jpg`（已落地） |
| 封面缓存 | P0 | 256px PNG 磁盘缓存（已落地）；LRU 内存淘汰待做 |
| 搜索 | P0 | 歌曲/专辑/艺术家/歌单，支持中文与英文 |
| 排序/筛选 | P0 | 标题、艺术家、专辑、时长、添加时间、播放次数 |
| 专辑/艺术家页 | P0 | 专辑网格、专辑详情、艺术家详情 |
| 文件监听 | P1 | 监听音乐目录变化，防抖后增量更新 |
| 最近添加/最近播放 | P1 | 首页快捷入口 |
| 缺失文件处理 | P1 | 标记不可用，支持重新定位 |
| 标签编辑 | P2 | 单曲标题/艺术家/专辑/封面修改，写回文件 |
| 重复歌曲检测 | P2 | 按音频指纹或标题+时长提示 |
| 智能歌单 | P2 | 按规则自动生成（年代、流派、播放次数等） |

**验收**：1 万个文件首次扫描期间 UI 可操作；扫描中断后重扫不重复入库；删除文件后曲库能清理或标记。

### 3.3 队列、歌单与历史

| 功能 | 优先级 | 说明 |
| --- | --- | --- |
| 播放队列 | P0 | 当前队列、下一首预览、拖拽排序、清空 |
| 立即播放/下一首播放 | P0 | 右键菜单与快捷操作 |
| 用户歌单 | P0 | 新建、重命名、删除、增删歌曲、拖拽排序 |
| 收藏 | P1 | “我喜欢的音乐”内置歌单 |
| 播放历史 | P1 | 最近播放、播放次数、上次播放位置 |
| M3U/M3U8 | P1 | 导入/导出，路径失效提示 |
| 随机算法 | P0 | 不放回随机；开启随机后“上一首”按历史回退 |
| 播放恢复 | P0 | 启动时恢复上次队列、歌曲、进度、音量、模式 |
| 撤销删除 | P2 | 歌单移除歌曲后的短时撤销 |
| 智能歌单 | P2 | 与 3.2 共用规则引擎 |

**验收**：重启应用后队列与进度恢复；随机播放一轮内不重复；歌单增删改立即持久化。

### 3.4 界面（vgui）

| 功能 | 优先级 | 说明 |
| --- | --- | --- |
| 主窗口布局 | P0 | 侧边栏 + 内容区 + 底部播放栏 |
| 页面 | P0 | 首页、歌曲、专辑、艺术家、歌单、队列、设置 |
| 基础控件 | P0 | 按钮、图标按钮、滑块、进度条、文本框、列表、表格、滚动条、下拉框、开关、标签页、对话框、右键菜单、提示气泡 |
| 列表虚拟化 | P0 | 10 万行只渲染可视区域 |
| 多选与快捷键 | P0 | Ctrl/Shift 多选、空格播放暂停、方向键、Ctrl+F 搜索 |
| 主题 | P0 | 暗色/亮色，主题 token 化 |
| 高 DPI | P0 | 100%–200% 缩放，跨显示器 DPI 变化 |
| 动画 | P1 | 页面切换、悬停、进度、频谱平滑；尊重“减少动画”设置 |
| 自绘标题栏 | P1 | 无边框窗口 + 自绘最小化/最大化/关闭；处理 Snap 布局限制 |
| 全屏播放页 | P1 | 大封面、歌词、频谱、背景模糊 |
| 系统托盘 | P1 | 最小化到托盘、托盘菜单控制播放 |
| 迷你播放器 | P2 | 置顶小窗 |
| 无障碍 | P2 | UIA 暴露、屏幕阅读器、高对比度 |
| 自定义主题 | P2 | 用户主题包 |

**验收**：不同 DPI 下无模糊/错位；键盘可完成主要操作；列表滚动稳定 60 FPS；窗口缩放布局不破。

### 3.5 歌词与可视化

| 功能 | 优先级 | 说明 |
| --- | --- | --- |
| LRC 歌词 | P1 | 同名 `.lrc` 文件，时间轴高亮、自动滚动、偏移校准 |
| 内嵌歌词 | P1 | 读取标签中的歌词字段 |
| 全屏歌词 | P1 | 大字号、当前行居中、渐变过渡 |
| 频谱可视化 | P1 | FFT 频谱柱，对数频段，平滑/峰值保持 |
| 波形进度条 | P2 | 预生成波形，拖动预览 |
| 桌面歌词 | P2 | 独立置顶透明窗口 |
| 逐字歌词 | P2 | 增强 LRC / KRC 格式 |

**验收**：歌词与播放进度误差 < 100 ms；seek 后歌词立即跳转；频谱不阻塞音频线程。

### 3.6 系统集成（Windows）

| 功能 | 优先级 | 说明 |
| --- | --- | --- |
| 媒体键 | P1 | 播放/暂停、上一首、下一首 |
| SMTC | P1 | 系统媒体控制中心显示封面、标题、进度 |
| 单实例 | P1 | 二次启动转发文件参数到已有窗口 |
| 文件关联 | P1 | 安装时注册；双击文件播放 |
| 拖拽导入 | P0 | 文件/文件夹拖入窗口 |
| 防休眠 | P1 | 播放期间阻止系统睡眠 |
| 窗口状态记忆 | P1 | 位置、大小、最大化、页面 |
| 开机启动 | P2 | 设置项 |
| 全局快捷键 | P2 | 自定义组合键 |
| 任务栏缩略图按钮 | P2 | 播放/暂停/下一首 |

### 3.7 设置、数据与运维

| 功能 | 优先级 | 说明 |
| --- | --- | --- |
| 设置页 | P0 | 曲库、播放、音频、外观、快捷键、关于 |
| 配置持久化 | P0 | JSON 配置文件，原子写入 |
| 曲库持久化 | P0 | **单个 JSON 文件**（nlohmann-json），原子写入 + `.bak` 备份，`schema_version` 版本演进；不引入 SQLite |
| 日志 | P0 | 滚动日志，崩溃时保留上下文 |
| 崩溃转储 | P1 | Windows MiniDump |
| 备份/恢复 | P2 | 导出歌单与设置 |
| 便携模式 | P2 | 配置与曲库 JSON 放在程序目录（检测 `portable.flag`） |

---

## 4. 信息架构与界面

### 4.1 主窗口

```text
┌──────────────────────────────────────────────────────────────────────┐
│  ◉ 音乐库          [搜索歌曲、专辑、艺术家...]            —  □  ×    │
├──────────────┬───────────────────────────────────────────────────────┤
│              │                                                       │
│  首页        │   最近播放                              查看全部 →     │
│  歌曲        │   ┌────────┐ ┌────────┐ ┌────────┐ ┌────────┐        │
│  专辑        │   │ 封面   │ │ 封面   │ │ 封面   │ │ 封面   │        │
│  艺术家      │   └────────┘ └────────┘ └────────┘ └────────┘        │
│  歌单        │                                                       │
│  队列        │   最近添加                                            │
│              │   ┌───────────────────────────────────────────────┐   │
│  + 新建歌单  │   │ #  标题            艺术家        专辑     时长 │   │
│              │   │ 1  Song Title      Artist        Album    3:45 │   │
│              │   │ 2  ...                                        │   │
│              │   └───────────────────────────────────────────────┘   │
├──────────────┴───────────────────────────────────────────────────────┤
│  ┌────┐ 歌曲名                    ⏮  ▶  ⏭                             │
│  │封面│ 艺术家 · 专辑       1:23 ━━━━━●━━━━━━━━━━━━━━ 3:45   🔊━━●    │
│  └────┘                                                              │
└──────────────────────────────────────────────────────────────────────┘
```

### 4.2 页面清单

| 页面 | 主要内容 |
| --- | --- |
| 首页 | 最近播放、最近添加、收藏、快捷入口 |
| 歌曲 | 全部歌曲表格，搜索、排序、多选、右键菜单 |
| 专辑 | 封面网格，支持按艺术家/年份筛选；专辑详情 = 封面 + 曲目表 |
| 艺术家 | 艺术家列表；详情 = 热门歌曲、专辑、全部歌曲 |
| 歌单 | 歌单列表；详情 = 曲目表 + 拖拽排序 |
| 队列 | 当前播放、接下来、历史；拖拽调整 |
| 全屏播放 | 大封面、歌词/频谱切换、背景模糊 |
| 设置 | 曲库目录、扫描、音频输出、EQ、外观、快捷键、关于 |

### 4.3 关键交互

- 双击歌曲：替换当前队列并从该曲开始播放。
- 右键歌曲：播放、下一首播放、添加到队列、从队列移除、复制文件路径、歌曲信息（已实现，见 `VguiHost.cpp` 的 `open_track_menu`；示例数据无文件路径时只启用「歌曲信息」）。
- 拖拽歌曲到队列/歌单：追加或插入到指定位置。
- 拖拽文件/文件夹到窗口：导入并播放；拖到歌单则加入歌单。
- 点击底部封面：展开全屏播放页。
- 搜索框：`Ctrl+F` 聚焦，`Esc` 清空，结果分组显示。
- 进度条：悬停显示时间，拖动实时预览，松开后 seek。
- 多选：`Ctrl+Click` 切换，`Shift+Click` 范围，`Ctrl+A` 全选。

### 4.4 快捷键

| 快捷键 | 功能 |
| --- | --- |
| `Space` | 播放/暂停 |
| `Ctrl+← / Ctrl+→` | 上一首/下一首 |
| `← / →` | 后退/前进 5 秒 |
| `↑ / ↓` | 音量 ±5% |
| `M` | 静音 / 恢复 |
| `Ctrl+O` | 打开音频文件 |
| `Ctrl+T` | 切换暗色/亮色主题 |
| `Ctrl+F` | 搜索 |
| `Ctrl+L` | 跳到队列页并定位当前播放歌曲 |
| `Ctrl+Q` | 退出 |
| `Esc` | 清空搜索 / 取消列表选择 |
| `F11` | 全屏播放页（待实现，随 M5 全屏页） |

> 已实现：`Space` / `Ctrl+←→` / `←→` / `↑↓` / `M` / `Ctrl+O` / `Ctrl+T` / `Ctrl+F` / `Ctrl+L` / `Esc` / `Ctrl+Q`，见 `VguiHost.cpp` 的 `on_key`。
> 焦点在输入框或滑块上时，vgui 会让控件先消费这些按键，因此不会与文字输入、拖动进度冲突。

---

## 5. 技术方案

### 5.1 技术选型

| 领域 | 选择 | 理由 |
| --- | --- | --- |
| 窗口/输入/音频设备 | SDL3（vcpkg manifest） | 通过 `vcpkg.json` 获取；输入、拖拽、高 DPI、音频设备 API 完整 |
| 渲染 | vgui / OVG（SDL3 GPU 后端） | 2D 矢量渲染、MSAA、文本与图片；无需自研渲染器 |
| 文本 | vgui + HarfBuzz + Fontconfig | UTF-8、多字体回退、IME、CJK；不再依赖 SDL3_ttf |
| GUI | vgui（git 子模块） | 保留模式控件树、布局、事件、主题、滚动、高 DPI 开箱即用 |
| 解码 | dr_mp3 / dr_flac / dr_wav / stb_vorbis（opusfile 待接入） | 按格式选用，控制 seek、gapless、DSP 链路 |
| 扩展格式 | Windows Media Foundation | 系统自带 AAC/M4A/WMA 解码，无额外二进制 |
| 元数据 | TagLib 2.0（vcpkg overrides 锁定） | 覆盖 MP3/FLAC/OGG/WAV 标签与音频属性；内嵌封面由 `complexProperties("PICTURE")` 统一读取 |
| 曲库持久化 | nlohmann-json（JSON 文件） | 单用户离线场景无并发写需求；可读、易备份、零服务依赖；字段演进用 `schema_version` |
| 封面解码 | stb_image + stb_image_resize2 + stb_image_write（已落地） | 实现集中在 `CoverArt.cpp`，用 STATIC 宏与 libovg 隔离符号 |
| 频谱 | kissfft | 轻量 FFT |
| 配置 | JSON（nlohmann/json 或自写） | 可读、易迁移 |
| 测试 | doctest | 单头文件，编译快 |
| 日志 | 自研轻量 logger | 避免额外依赖；后期可换 spdlog |

**不选 FFmpeg**：体积大、构建与许可复杂，v1 的格式范围用专项解码器即可覆盖。  
**不选 SDL3_mixer**：快速原型可用，但 gapless、EQ、可视化需要更细粒度的 PCM 控制，最终采用自建播放管线。  
**不选 ImGui/Qt**：使用 vgui 作为自研 GUI 基础；ImGui 的视觉与交互模型不适合正式桌面播放器，Qt 依赖过重。

### 5.2 模块架构

```text
┌─────────────────────────────────────────────────────────────┐
│                        UI (main thread)                     │
│  vgui host / Pages / Theme / Animation / PlayerController       │
│  PlayerController  ← 只读状态快照 + 命令接口                 │
└───────────────┬─────────────────────────────┬───────────────┘
                │ commands                    │ events / snapshots
┌───────────────▼───────────────┐   ┌─────────▼───────────────┐
│        Playback / Queue       │   │      Library Service    │
│  Player, Queue, PlayMode,     │   │  Scanner, Search,       │
│  History, Restore             │   │  Metadata, CoverCache   │
└───────────────┬───────────────┘   └─────────┬───────────────┘
                │                             │
┌───────────────▼───────────────┐   ┌─────────▼───────────────┐
│          Audio Engine         │   │       JSON 文件         │
│ Decoder → Resample → DSP →    │   │ tracks / albums /       │
│ RingBuffer → Audio Callback   │   │ artists / playlists ... │
└───────────────┬───────────────┘   └─────────────────────────┘
                │
┌───────────────▼───────────────┐
│     Platform (Windows)        │
│ SMTC / MediaKeys / Tray /     │
│ SingleInstance / Power        │
└───────────────────────────────┘
```

依赖方向：UI → Playback/Library → Audio/持久化；Platform 仅被 App 层调用。禁止 UI 直接触碰解码器和持久化文件。

### 5.3 音频管线

```text
文件 → Demux/Decode（源采样率、float32 立体声）
     → SDL_AudioStream（重采样/格式转换到设备格式）
     → 预加载缓冲（若干秒）
     → SPSC RingBuffer
     → Audio Callback：
          ReplayGain 增益 → 10 段 EQ → 音量平滑 → 限幅 → 输出
     → 可视化采样（FFT tap）
```

关键设计：

1. **线程分离**：解码线程只负责读文件、解码、重采样、填环形缓冲；音频回调只做 DSP 与拷贝。
2. **无锁回调**：环形缓冲使用 SPSC 无锁队列；回调中禁止 `new/delete`、`mutex`、日志、文件 IO。
3. **状态机**：`Stopped / Loading / Playing / Paused / Ended / Error`，所有状态变更通过主线程事件队列通知 UI。
4. **Seek**：解码器 seek → 清空 `SDL_AudioStream` 与环形缓冲 → 从目标位置重新预填充 → 恢复输出；对外只暴露“seek 完成”事件，避免 UI 时间跳变。
5. **Gapless**：当前曲目剩余不足阈值时，解码线程提前打开下一曲，裁掉编码延迟/padding 后无缝衔接；元数据切换在样本边界触发。
6. **交叉淡化**：两路解码 + 回调内混合；仅对支持 seek 的格式启用，默认关闭。
7. **音量/暂停**：对增益做 10–20 ms 平滑，避免爆音；暂停时保留队列位置。
8. **EQ**：10 段峰值滤波器（31/62/125/250/500/1k/2k/4k/8k/16k Hz，Q≈1.41），前置放大防削波；参数变化做平滑过渡。
9. **ReplayGain**：从标签读取 track/album gain 与 peak；应用增益后用软限幅防止削波。
10. **可视化**：回调将最近 2048 个样本写入三缓冲（triple buffer），UI 线程做 Hann 窗 + FFT，避免音频线程等待。

设备输出统一为 **float32 / 立体声 / 设备首选采样率（通常 48 kHz）**，源文件差异在解码线程消化。

### 5.4 vgui 集成与界面层

vgui 以 git 子模块形式引入：`third_party/vgui`（MIT，含嵌套子模块 `third_party/ovg`）。它提供保留模式控件树、Flexbox 风格布局、事件分发、主题、滚动、IME、高 DPI 和 SDL3 GPU 后端。项目不再自研基础控件，只在 `src/ui` 实现播放器页面、数据模型和少量自定义绘制控件。

#### 分层

```text
app_mgr / os_window（SDL3 窗口、输入、DPI）
  └─ gui_viewport
       └─ vgui_context（每个窗口一个控件树）
            ├─ 核心控件：Panel / Label / Button / Slider / Progress / Edit
            │           List / Tree / Menu / TabView / Dock / Image
            ├─ 覆盖层：Tooltip / Modal / Alert / Confirm / Prompt / Toast
            ├─ 主题：vgui_theme + vgui_style + ui_scale
            └─ 业务层（src/ui）
                 ├─ pages：首页 / 歌曲 / 专辑 / 艺术家 / 歌单 / 队列 / 设置
                 ├─ components：TrackList / SeekBar / CoverView / SpectrumView / LyricsView
                 └─ PlayerController：状态快照 + 命令接口
```

#### 集成约定

- **窗口与循环**：用 `app_mgr` 创建窗口、初始化 SDL3 GPU；每帧 `get_event()` → `vgui_update()` → `vgui_draw()`，由 vgui 后端提交。
- **线程边界**：主线程只做 UI；扫描、解码、封面加载在后台线程，通过主线程事件队列回传，禁止后台直接操作 `vgui_context`。
- **控件复用**：歌曲/专辑/队列列表使用 `VGUI_LIST` 的数据模型与虚拟行，不创建逐行控件；需要表格列时在 `src/ui` 封装。
- **主题**：设计 token 映射为文件顶部的**可变**调色板（`apply_palette`）+ `vgui_theme`。注意 vgui 控件的颜色在创建时就烘进控件，无法逐控件热更新，所以切换主题时只置 `pending_ui_rebuild`，在下一帧（已脱离事件回调栈）清空 root 重建整棵 UI（`rebuild_ui`），并先重置 `Shell` 里的控件引用与显示缓存——否则 `refresh_player` 会访问已销毁控件，`set_text` 也会因缓存命中而跳过写入，导致新控件空白。
- **自定义控件**：封面、频谱、歌词、进度条等通过 vgui C API 或 `VGUI_CUSTOM` + OVG 绘制实现。
- **字体**：使用 vgui/OVG + HarfBuzz + Fontconfig，启动时注册中文回退链；字体文件随安装包分发，避免依赖系统差异。
- **高 DPI**：遵循 vgui 的 `ui_scale`，布局用逻辑像素；窗口尺寸变化时同步 `vgui_context_set_size()`。
- **系统交互**：文件选择用 vgui 的 `file_dialog.h`；拖拽用 SDL3 `DROP_FILE` 事件接入 vgui 的 drop 流程。

#### 视觉规范（v1）

- 8 px 间距网格；圆角 8/12 px；底部播放栏高 88 px（实际实现采用 92 px，见下方说明）；侧边栏宽 220 px。
- 注：设计稿标注播放栏高 88 px，但 M2 实现中按 92 px 落地（`VguiHost.cpp` 的 `kPlayerBarH`），以便容纳封面 + 标题/副标题两行文本 + 控制按钮而不过于拥挤；后续若需严格对齐设计稿可回退为 88 px。
- 播放栏采用**三段式**：左侧封面 + 曲目信息（固定 248 px）、中间控制按钮行 + 进度条（进度条占满中列，时间贴两端）、右侧喇叭图标 + 音量滑条（固定 150 px）。早期版本把进度条、控制按钮、音量塞进同一行，1120 px 下过于拥挤。
- 内容区（`shell.content`）开启纵向滚动：首页在 760 px 高的窗口里放不下 4 张封面卡 + 6 行表格，滚动比截断更合理；歌曲/队列页靠内部列表滚动，不受影响。
- vgui 的 `VGUI_LIST` 默认宽度来自 `style.list.req_width`（220 px），只调用 `vgui_widget_set_grow` 不会横向拉伸，必须 `vgui_widget_set_size(list, 0, 0)` 让父级 `ALIGN_STRETCH` 生效。
- vgui 只有整圈边框、没有单边边框；表格的「只有横线没有网格」效果用 1 px 分隔线面板实现（`add_hairline`）。
- exe 的 PE 图标：`src/ui/AppIcon.h` 程序化绘制，`assets/app.rc` 引用 `assets/icons/app.ico`（由 `tools/make_icon.cpp` 生成，与窗口图标同源）。
- 暗色为主，强调色可配置；标题 20–24 px，正文 14 px，辅助文字 12 px。
- 封面圆角 8 px；悬停抬升 1–2 px；过渡 120–180 ms。
- 图标使用 Lucide（ISC）或 SVG 预渲染图集，通过 `VGUI_IMAGE` 使用。

### 5.5 曲库与数据持久化

> **实现决策（2026-11-06）**：曲库**不引入 SQLite**，目录与曲目统一存放在单个 JSON 文件
> （`library.json`，nlohmann-json）。理由：离线单用户、无并发写、数据量以万首计，
> 不需要事务/WAL；JSON 可读、易备份、零服务依赖，字段演进用 `schema_version` 管理。
> 下述「扫描流程」「增量判断」已按此落地；原 SQL Schema 仅作为字段设计的来源保留在
> 「JSON 结构」小节的字段表中。

#### 扫描流程（已实现）

1. 用户添加根目录 → 写入 `folders` 数组。
2. 扫描线程递归遍历，过滤隐藏/系统目录与不支持扩展名。
3. 对每个文件读取 `path + size + mtime`，与 JSON 中的 `tracks` 比对：
   - 新文件：TagLib 解析标签与音频属性（缺项由文件名启发式、解码器兜底）→ 入库。
   - 变化：重新解析并更新，保留 `added_at` / `play_count` 等用户数据。
   - 未变化：**复用旧记录，跳过解码**。
4. 扫描结束后处理「本次未出现」的文件：目录可访问则删除；目录不可达（移动硬盘断开等）
   则保留并标记 `missing`，**绝不因临时不可达清空曲库并写盘**。
5. 结果在后台线程序列化 + 原子落盘，通过 `pending_` 交给主线程 `consume_dirty()` 应用，
   UI 帧循环不阻塞。
6. 封面在同一次后台扫描中生成（已落地）：TagLib `complexProperties("PICTURE")` 取内嵌图，无内嵌则找同目录 `cover.*` / `folder.*`；stb_image 解码 → 居中裁方 → stb_image_resize2 缩到 256px → PNG 写入与 `library.json` 同级的 `covers/`。文件名是 `path + size + mtime` 的哈希，无封面写 `.none` 哨兵；曲目只存文件名，二次扫描命中缓存不再解析标签。WAV 跳过内嵌解析（部分编码器产出的 RIFF/ID3v2 会让 TagLib 阻塞），统一走同目录回退。

#### 搜索（当前实现）

- 内存中对标题 / 艺术家 / 专辑做 UTF-8 大小写无关子串匹配，随输入实时过滤。
- 后续大曲库可引入索引或分词加速，不依赖 SQLite FTS5。
- 结果分组：歌曲、专辑、艺术家、歌单；每组限制条数，支持"查看全部"（分组待实现）。
- 输入防抖 120 ms；搜索在后台线程执行，UI 显示旧结果直到新结果返回（待实现）。

#### 数据文件（JSON）

单文件 `library.json`，UTF-8 编码，结构如下：

```json
{
  "schema_version": 1,
  "saved_at": 1793931427,
  "folders": ["/music", "/albums"],
  "tracks": [
    {
      "path": "/music/Artist - Title.mp3",
      "title": "Title",
      "artist": "Artist",
      "album": "Album",
      "album_artist": "",
      "genre": "",
      "year": 2024,
      "track_no": 1,
      "disc_no": 1,
      "duration_ms": 225000.0,
      "sample_rate": 44100,
      "channels": 2,
      "bitrate": 0,
      "format": ".mp3",
      "file_size": 5242880,
      "mtime": 1793862878,
      "added_at": 1793931427,
      "missing": 0,
      "play_count": 0,
      "last_played_at": 0
    }
  ]
}
```

| 字段组 | 说明 |
| --- | --- |
| 顶层 | `schema_version`（版本）、`saved_at`（写入时间）、`folders[]`（根目录）、`tracks[]`（曲目） |
| 标识与路径 | `path`（UTF-8 绝对路径，唯一键） |
| 元数据 | `title` / `artist` / `album` / `album_artist` / `genre` / `year` / `track_no` / `disc_no` |
| 音频信息 | `duration_ms` / `sample_rate` / `channels` / `bitrate` / `format` |
| 增量判断 | `file_size` + `mtime`（Unix 秒）+ `path` |
| 用户数据 | `added_at` / `play_count` / `last_played_at` / `missing` |

实现约定：

- 曲目 `id` 不落盘；加载后按「专辑 → 碟号 → 曲号 → 标题」排序重新分配，保证 UI 列表稳定。
- 中文路径与标签以 UTF-8 原样写入（不转义）；Windows 下路径字符串统一经 `u8string()` 转换，
  避免本地代码页（GBK）污染 JSON 与播放队列。
- 原子写入：`library.json.tmp` → 备份 `library.json.bak` → `std::filesystem::rename` 替换；
  失败自动从 `.bak` 回滚。加载时字段缺失/类型错误回退默认值，主文件损坏回退 `.bak`，
  `schema_version` 高于当前版本则拒绝读取。
- 后台线程负责扫描、序列化与落盘，结果通过 `pending_` 交给主线程 `consume_dirty()` 应用；
  主线程查询只读内存数据，无数据竞争。
- 专辑 / 艺术家不落盘，加载后由 `tracks` 聚合得出，避免冗余与不一致。


### 5.6 线程模型

| 线程 | 职责 | 禁止事项 |
| --- | --- | --- |
| UI/Main | SDL 事件、布局、绘制、命令下发 | 文件 IO、解码、JSON 序列化 |
| Audio Callback | 取环形缓冲、DSP、写设备 | 分配、锁、日志、异常 |
| Decoder | 解码、重采样、填缓冲、提前加载下一曲 | 直接更新 UI |
| Scanner Pool | 遍历、元数据、封面提取；2–4 线程 | 直接写共享 UI 数据 |
| DB Writer | 串行写事务、批量更新、迁移 | 长时间阻塞扫描 |
| Cover Loader | 封面解码、缩放、缩略图 | 持有 UI 锁 |
| File Watcher | 目录事件、防抖、触发增量扫描 | 直接扫描 |

线程间通信：

- UI → 播放器：命令队列（play/pause/seek/next/set_volume/…）。
- 播放器 → UI：事件队列（state_changed/track_changed/position/ended/error），主线程每帧消费。
- 解码 → 音频：SPSC 环形缓冲。
- 扫描 → UI：批量 `library_changed` 事件，合并刷新。
- 可视化：三缓冲快照 + 原子序号。

### 5.7 数据与路径

| 内容 | 位置 |
| --- | --- |
| 配置 | `%APPDATA%\MusicPlayer\config.json` |
| 曲库数据 | `%APPDATA%\music\MusicPlayer\library.json` |
| 封面缩略图缓存 | `%APPDATA%\music\MusicPlayer\covers\`（与 `library.json` 同级；便携模式 `.\data\covers\`） |
| 日志 | `%LOCALAPPDATA%\MusicPlayer\logs\` |
| 崩溃转储 | `%LOCALAPPDATA%\MusicPlayer\crash\` |
| 歌词 | 与音频同目录的 `.lrc`，或内嵌标签 |

便携模式（P2）：检测程序目录下 `portable.flag`，全部数据改放 `.\data\`。

---

## 6. 项目结构

```text
music/
├─ CMakeLists.txt
├─ CMakePresets.json
├─ vcpkg.json                  # vcpkg manifest（SDL3、vgui 依赖）
├─ cmake/
│  ├─ CompilerWarnings.cmake
│  ├─ Dependencies.cmake
│  └─ Packaging.cmake
├─ assets/
│  ├─ fonts/
│  ├─ icons/
│  └─ themes/
├─ docs/
│  └─ player-plan.md
├─ src/
│  ├─ music.cpp
│  ├─ app/
│  │  ├─ Application.h/.cpp      # 生命周期、事件循环、页面路由
│  │  ├─ PlayerController.h/.cpp # UI 与播放/曲库的桥
│  │  ├─ Config.h/.cpp
│  │  └─ Paths.h/.cpp
│  ├─ audio/
│  │  ├─ AudioEngine.h/.cpp
│  │  ├─ Decoder.h               # 统一解码接口
│  │  ├─ decoders/               # mp3/flac/wav/vorbis/opus/mf
│  │  ├─ RingBuffer.h
│  │  ├─ Equalizer.h/.cpp
│  │  ├─ ReplayGain.h/.cpp
│  │  └─ VisualizerTap.h/.cpp
│  ├─ playback/
│  │  ├─ Player.h/.cpp
│  │  ├─ Queue.h/.cpp
│  │  ├─ PlayMode.h/.cpp
│  │  └─ History.h/.cpp
│  ├─ library/
│  │  ├─ LibraryService.h/.cpp
│  │  ├─ Scanner.h/.cpp
│  │  ├─ MetadataReader.h/.cpp
│  │  ├─ CoverArt.h/.cpp        # 封面提取 / 缩略图磁盘缓存
│  │  ├─ Search.h/.cpp
│  │  └─ JsonStore.h/.cpp        # library.json 读写（当前内联于 LibraryService）
│  ├─ ui/
│  │  ├─ VguiHost.h/.cpp       # app_mgr / viewport / vgui_context 封装
│  │  ├─ Theme.h/.cpp
│  │  ├─ pages/
│  │  ├─ components/
│  │  └─ overlays/
│  ├─ platform/
│  │  └─ win32/
│  │     ├─ Smtc.h/.cpp
│  │     ├─ MediaKeys.h/.cpp
│  │     ├─ Tray.h/.cpp
│  │     ├─ SingleInstance.h/.cpp
│  │     └─ Power.h/.cpp
│  └─ util/
│     ├─ ThreadPool.h
│     ├─ Log.h/.cpp
│     ├─ Time.h/.cpp
│     ├─ Strings.h/.cpp
│     └─ Filesystem.h/.cpp
├─ tests/
│  ├─ test_queue.cpp
│  ├─ test_playlist.cpp
│  ├─ test_lrc.cpp
│  ├─ test_eq.cpp
│  ├─ test_scanner.cpp
│  └─ data/
├─ third_party/
│  ├─ vgui/                   # git 子模块：vgui + 嵌套 ovg
│  └─ ...                     # 单头文件库（dr_libs/stb/kissfft/doctest）
```

### CMake 目标

- `music_core`（静态库）：audio、playback、library、util、ui 核心，便于测试。
- `music`（可执行）：`src/music.cpp` + 平台集成 + 资源拷贝，链接 `SDL3::SDL3`、`vgui::vgui`。
- `music_tests`（可执行）：doctest，链接 `music_core`。
- 依赖目标：`SDL3::SDL3`、`vgui::vgui`、`nlohmann_json::nlohmann_json`、`TagLib::tag`（静态，需先 `find_package(ZLIB)` 解析 `ZLIB::ZLIB`）；`stb_vorbis` 随 stb 头文件直接编译，无链接目标；`Opus::opusfile` 待接入。
- vgui 通过 `add_subdirectory(third_party/vgui EXCLUDE_FROM_ALL)` 引入；关闭其 samples、editor kit、chart 和 install，缩短构建时间。
- 现有 `CMakeLists.txt` 已统一为 C++23；MSVC 使用 `/W4 /permissive- /utf-8`，Debug 可选 ASan，Release 可选 LTO。

### 依赖获取

根目录 **vcpkg manifest**（`vcpkg.json`，baseline `45f9f39`）已声明 vgui 所需依赖：

```text
sdl3[vulkan]、pkgconf、drlibs、stb、glm、nlohmann-json、taglib、glslang、vulkan、
vulkan-memory-allocator、icu、harfbuzz[icu]、fontconfig、entt、clipper2
```

- CMakePresets 通过 `VCPKG_ROOT` 自动使用 vcpkg 工具链，目标 triplet 为 `x64-windows-static`。
- `taglib` 通过 `overrides` 锁定 **2.0**：该版本本机 vcpkg 缓存已有源码与二进制，可离线安装；baseline 默认的 2.3.1 需要联网下载源码。
- vcpkg 安装目录设为 `out/vcpkg_installed`，不污染源码树。
- 单头文件库直接放入 `third_party/`：dr_libs、stb、kissfft、doctest。
- 若需要离线构建 SDL3，可额外提供 `MUSIC_SDL3_PATH` 缓存变量；默认走 vcpkg。

### 许可注意

| 依赖 | 许可 | 备注 |
| --- | --- | --- |
| SDL3 | Zlib / MIT / Apache-2.0 / BSD-3 | 友好 |
| vgui / OVG | MIT | git 子模块，保留 LICENSE |
| TagLib 2.0 | LGPL-2.1 / MPL-1.1 | 当前静态链接；闭源分发需改动态链接并保留声明 |
| nlohmann-json | MIT | 友好（header-only） |
| dr_libs / stb / kissfft | Public Domain / MIT / BSD | 友好 |
| stb（stb_vorbis） | Public Domain / MIT | 友好，header-only；opusfile 待接入 |
| Noto Sans SC | OFL-1.1 | 随包分发许可文本 |
| Lucide | ISC | 友好 |

> 若发布闭源安装包，优先动态链接 TagLib；或在许可评估后替换为自研标签解析（工作量大，不推荐 v1）。

---

## 7. 里程碑

> 按 1 名熟悉 C++/SDL 的开发者全职估算，含自测与修复；实际以验收标准为准。
>
> **当前进度（2026-11-05）**：M0 完成；M1 音频内核完成（WAV/MP3/FLAC、播放/暂停/seek/音量、无头测试）；M2 基本完成（主窗口、七页导航、三段式播放栏、曲目右键菜单、键盘快捷键、明暗主题切换、exe 图标；播放控制接通真实音频）。
> **M3 第一刀（2026-11-06）**：曲库后端（Track/LibraryService）落地，顶栏「扫描曲库」接 `vgui::select_folder` 后台递归扫描；歌曲/首页/专辑/艺术家页改为真实数据（文件名启发式元数据 + 解码器读真实时长），双击/右键菜单走真实路径播放。当时为内存存储。
> **M3 第二刀（2026-11-06）**：持久化方案定为 **JSON 文件替代 SQLite**。`LibraryService` 增加 `load/save`（nlohmann-json、`schema_version`、原子写入 + `.bak` 回退），默认 `%APPDATA%\music\MusicPlayer\library.json`，支持 `portable.flag` 便携模式；扫描改为 `path + size + mtime` 增量判断（未变化跳过解码），目录不可达时保留记录并标记 `missing` 而非清空曲库；后台线程完成扫描/序列化/落盘，结果经 `pending_` 由主线程 `consume_dirty()` 应用，无数据竞争。统一 UTF-8 路径（`u8string()`）修复中文路径。启动自动恢复曲库，设置页显示曲目数与数据文件位置。`--library-test <dir>` 覆盖 JSON 往返、增量、目录不可达保护。
> **M3 第三刀（2026-11-06）**：接入 **TagLib 2.0** 读取真实标签（标题/艺术家/专辑/专辑艺术家/流派/年份/音轨号/碟号/时长/采样率/声道/比特率），文件名启发式降级为只补空缺字段；`audio/Decoder` 增加 **OGG Vorbis** 分支（`stb_vorbis`，FILE* 流式 + `_wfopen` 中文路径 + seek/时长），曲库扩展名加入 `.ogg` / `.oga`。`--library-test` 增加元数据覆盖率断言；ffmpeg 生成带中文标签的 MP3/FLAC/OGG/WAV 样本，四种格式解码、中文路径播放、JSON 往返与 UI 冒烟均验证通过。
> **M3 第四刀（2026-11-06）**：落地**封面提取与缩略图缓存**。新增 `src/library/CoverArt.{h,cpp}`：TagLib `complexProperties("PICTURE")` 跨格式统一读取内嵌图片，回退同目录 `cover.jpg` 等；stb_image 解码、居中裁方、stb_image_resize2 缩到 256×256、stb_image_write 写 PNG；缓存名按 `path+size+mtime` 哈希（纯 ASCII，中文路径安全），无封面写 `.none` 哨兵。`Track.cover` / `AlbumRef.cover` 随 JSON 持久化，专辑封面取第一首带图曲目。UI 用 `PANEL + VGUI_IMAGE` 显示专辑卡与播放栏 52×52 封面，纹理按 key 跨主题重建复用；无封面回退哈希底色 + 程序化 ♪ 纹理。`--library-test` 增加 256×256 缓存、JSON 往返、增量不重复生成、中文 sidecar 回退断言。UI 截图实测：带内嵌封面的 MP3/FLAC 在首页专辑卡与播放栏正确显示彩条封面，无封面专辑显示 ♪ 占位。
> 仍待做：Opus 解码（需联网安装 `opusfile`）、搜索分组/防抖、扫描线程池、封面 LRU 内存淘汰、播放历史与歌单（M4）。

### M0：工程基础（2–3 天）

- 整理 CMake：`music_core` / `music` / `music_tests`，C++23 统一。
- 通过 vcpkg manifest 接入 SDL3（`sdl3[vulkan]`）与 vgui 依赖；添加 vgui 子模块及嵌套 ovg 子模块。
- 封装 vgui 启动：`app_mgr`、窗口、`vgui_context`、事件循环、VSync、FPS 统计。
- 建立 `assets/`、`tests/` 骨架与日志、配置、资源拷贝。

**验收**：`cmake --preset x64-debug` + 构建 + 运行出窗口；Ctrl+C/关闭正常退出；`music.exe` 能打印 SDL3 与 vgui 版本。

### M1：音频内核（5–7 天）

- 解码接口 + WAV/MP3/FLAC 解码器。
- 环形缓冲、SDL3 音频设备、播放/暂停/停止/seek/音量。
- 播放位置、时长、结束事件。
- 无设备/设备切换/错误处理。
- 单元测试 + 无头集成测试（`SDL_AUDIODRIVER=dummy`）。

**验收**：命令行或临时界面播放三首不同格式；seek 后音频与时间一致；连续切歌无爆音。

### M2：vgui 集成与主界面（5–8 天）

- 封装 `app_mgr` / `gui_viewport` / `vgui_context` 生命周期与帧循环。
- 主题映射、DPI、字体回退、文件对话框。
- 主窗口布局：侧边栏、内容区、底部播放栏。
- 歌曲列表页 + 播放控制接通真实音频。
- 快捷键、右键菜单、对话框。

**验收**：可用键盘与鼠标完成播放/暂停/切歌/调音量/拖动进度；100% 与 150% DPI 正常；窗口缩放布局正确。

### M3：曲库（7–10 天）

- JSON 持久化：原子写入 + `.bak` 备份、`schema_version` 演进、损坏回退。
- 增量扫描（`path + size + mtime`）与目录不可达保护。
- 扫描线程池（2–4 线程）、封面 LRU 内存淘汰、Opus 解码（`opusfile` 依赖）。
- 歌曲/专辑/艺术家页面、搜索、排序。
- 扫描进度与错误提示。

**验收**：扫描 1 万文件期间 UI 可操作；重启后曲库完整（JSON 往返已验证）；TagLib 中文标签与音频属性正确（多格式样本已验证）；中文路径无乱码（UTF-8 已验证）；内嵌封面与同目录回退、256px 缓存、UI 显示均已实测通过。

### M4：队列与歌单（5–7 天）

- 队列模型、下一首/加入队列、拖拽排序。
- 歌单 CRUD、增删歌曲、排序、收藏。
- 播放模式、随机算法、历史。
- 播放状态持久化与恢复。
- M3U/M3U8 导入导出。

**验收**：重启恢复队列/进度/模式；随机一轮不重复；歌单操作即时落库。

### M5：播放页、歌词、可视化、EQ（6–8 天）

- 全屏播放页、封面背景、动画。
- LRC/内嵌歌词、同步高亮、偏移。
- FFT 频谱与波形（P2 波形）。
- 10 段 EQ、预设、ReplayGain、淡入淡出/gapless。

**验收**：歌词误差 < 100 ms；EQ 调整实时生效且无爆音；频谱 60 FPS 且音频无卡顿；gapless 专辑边界无可闻间隙。

### M6：Windows 集成（4–6 天）

- SMTC、媒体键、托盘、单实例、文件关联、防休眠。
- 窗口状态记忆、启动参数、拖拽文件。
- 安装包与卸载注册。

**验收**：系统媒体面板显示正确信息并可控制；双击关联文件能播放；二次启动不新开实例。

### M7：性能、测试与发布（5–7 天）

- 10 万首合成曲库压测：扫描、列表、搜索、内存。
- 长时间播放测试、崩溃转储、日志。
- 打包（CPack ZIP/NSIS）、图标、版本信息、许可文件。
- 用户文档与快捷键说明。

**验收**：达到第 1.3 节全部指标；安装/卸载干净；首次启动引导添加音乐目录。

**总工期估算**：约 38–56 个工作日（8–11 周）。  
若需缩短，可先砍 P2，并把 P1 的交叉淡化、标签编辑、桌面歌词后置；M0–M4 是不可压缩的主干。

---

## 8. 测试与质量

### 8.1 单元测试

- 队列：插入、删除、重排、随机、上一首/下一首、循环边界。
- 歌单：增删、去重、M3U 解析/导出、缺失文件。
- 播放模式：顺序/循环/单曲/随机；随机不立即重复。
- 时间与字符串：毫秒格式化、长标题省略、Unicode 路径。
- LRC：多时间戳、偏移、非法行、UTF-8/BOM。
- EQ：滤波器系数、频响 sanity、参数平滑。
- JSON 持久化：写入/读回往返、增量判断、字段缺失容错、`.bak` 回退、目录不可达不清空。
- 扫描：新增/修改/删除/重命名/无权限目录。

### 8.2 集成测试

- 解码已知音频文件，比较 PCM 哈希或前 N 个样本。
- seek 到多个位置，校验输出与预期片段。
- gapless 边界连续性（样本级）。
- `SDL_AUDIODRIVER=dummy` 下完整播放流程。
- 扫描 1 万文件耗时与内存。
- `schema_version` 从 1 → 最新版本的加载兼容。

### 8.3 手工验收

- 高 DPI（100%/125%/150%/200%）、多显示器拖动。
- 中文/日文/韩文/emoji 标签与路径。
- 损坏文件、零字节文件、超长文件、无权限目录。
- 蓝牙耳机断连/重连、默认设备切换、独占被占用。
- 睡眠/唤醒、锁屏、远程桌面。
- 连续 8 小时播放与反复切歌。

### 8.4 性能预算

| 项目 | 预算 |
| --- | --- |
| UI 帧时间 | < 16.6 ms（复杂页面 < 25 ms） |
| 音频回调 | < 2 ms（48 kHz / 256 帧） |
| 封面纹理内存 | LRU 上限 128 MB（当前按 key 全缓存，LRU 淘汰待做） |
| 列表行对象 | 仅可视区域 + 少量缓冲 |
| 启动时 DB 查询 | < 100 ms（先显示骨架，再异步加载） |
| 扫描吞吐 | ≥ 300 文件/秒（SSD，读取元数据） |

---

## 9. 风险与对策

| 风险 | 影响 | 对策 |
| --- | --- | --- |
| vgui 集成与定制成本 | 拖慢整体进度 | 先跑通 vgui demo 的窗口/事件/绘制链路；业务页面复用内置控件，仅自定义必要的封面/频谱/歌词控件 |
| 中文文本/IME 输入 | 搜索框不可用 | 首期就接 SDL_ttf 字体回退与 SDL IME；准备中文测试集 |
| 大曲库扫描慢 | 用户等待 | 增量扫描、批量事务、元数据线程池、先展示后补全 |
| 音频爆音/卡顿 | 核心体验失败 | 无锁环形缓冲、增益平滑、回调零分配、欠载计数与日志 |
| Gapless/交叉淡化复杂 | 专辑听感差 | 先实现普通播放；gapless 作为独立模块 + 样本级测试；交叉淡化默认关闭 |
| 格式覆盖不足 | 用户文件无法播放 | v1 明确支持列表；AAC 走 Media Foundation；后续可引入 FFmpeg 作为可选后端 |
| TagLib LGPL（当前静态） | 分发合规 | 发布前改动态链接；保留许可与源码获取说明；发布前法务确认 |
| Windows 媒体集成 | 系统体验缺失 | SMTC/托盘隔离在 `platform/win32`，可独立开关；先做媒体键 |
| 自绘标题栏 Snap 布局 | Win11 体验不完整 | 首版用原生标题栏；自绘标题栏需验证 `WM_NCHITTEST`/DWM 方案 |
| 字体版权 | 无法分发 | 仅使用 OFL/Apache 字体并附许可 |
| JSON 文件损坏 | 曲库丢失 | 原子写入、`.bak` 自动回退、字段容错、启动时 `schema_version` 校验 |
| 长时间运行内存增长 | 稳定性问题 | 封面 LRU、纹理释放、事件队列上限、8 小时压测 |

---

## 10. 版本切片建议

### v0.1 内部原型（M0–M1）

- 打开文件播放、暂停、seek、音量。
- 无完整曲库，验证音频管线与延迟。

### v0.5 可用版（M2–M4）

- 本地曲库、搜索、专辑/艺术家、队列、歌单、播放模式、状态恢复。
- 可日常替代系统播放器的基础功能。

### v1.0 发布版（M5–M7）

- 歌词、频谱、EQ、gapless、SMTC、托盘、安装包、性能达标。
- 完整验收清单通过。

---

## 11. 下一步（可立即执行）

1. **定构建（已完成）**：vcpkg manifest 已接入 SDL3 与 vgui 依赖，vgui + ovg 子模块已添加；下一步建立 `music_core` / `music_tests` 目标。
2. **打通最小闭环**：SDL3 窗口 → 事件循环 → 打开 WAV/MP3 → 播放/暂停/seek/音量 → 底部播放栏。
3. **搭 vgui 骨架**：封装 `app_mgr` / `vgui_context`，接入主题与字体回退；先用内置 Button/Slider/List 做“歌曲列表 + 播放栏”一屏。
4. **定数据契约**：`Track`/`QueueItem`/`PlayerSnapshot` 结构体与事件枚举，保证 UI 与播放/曲库解耦。
5. **建测试基线**：doctest 接入，先覆盖队列、时间格式化、LRC、M3U。
6. **定视觉稿**：主窗口、全屏播放页、设置页三张高保真稿，再扩展自定义控件。

> 建议先做“垂直切片”而不是先写通用框架：一条真实歌曲从磁盘 → 解码 → 出声 → UI 进度 → 暂停 → seek 全链路跑通，再横向扩展曲库与控件。
