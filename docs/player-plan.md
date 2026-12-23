# 音乐播放器功能规划（v1）

> 目标平台：Windows 10/11 x64 桌面端（[架构支持范围](decisions/windows-x64-only.md)）\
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
- 移动端、macOS/Linux、Windows 非 x64 构建（代码尽量可移植，但只验收 Windows x64）。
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
| 格式支持 | P0 | MP3、FLAC、WAV、OGG Vorbis、Opus（全部已落地） |
| 格式扩展 | P1 | M4A/AAC（Windows Media Foundation）、AIFF（M4A/WMA 已落地；裸 ADTS .aac 与 AIFF 明确不收录） |
| 基本控制 | P0 | 播放/暂停/停止、上一首/下一首、进度拖动、音量/静音（已落地） |
| 播放模式 | P0 | 顺序、列表循环、单曲循环、随机（不放回），均已落地 |
| 输出设备 | P1 | 枚举/切换音频设备，热插拔处理（已落地：设置页「播放」卡循环切换输出设备并按设备名持久化，切换走热插拔重建保持曲目与位置，期望设备打开失败时回退系统默认） |
| 无缝播放 | P1 | 专辑内 gapless，处理 MP3 编码延迟与 padding（已落地，M5） |
| 淡入淡出 | P1 | 暂停淡出、切歌淡入；交叉淡化 0–12 秒可配置（已落地：暂停淡出/恢复淡入约 70 ms；设置页「交叉淡化」可调 0.5–12 秒双流混音无缝衔接，`--crossfade-test` 覆盖） |
| ReplayGain | P1 | 音轨/专辑增益，防削波（已落地：设置页开关，读取 FLAC/OGG/MP3/MP4 增益标签并在 EQ 后归一，交叉淡化两流各自系数；旧曲库升级后自动补扫 RG 值） |
| 播放速度 | P2 | 0.5x–2.0x，保持音高（已落地（变速且音调随之变化，非不变调拉伸）：SDL 流频率比七档 0.5–2.0×，播放栏按钮/[ ] 键调节并持久化，`--speed-test` 覆盖 2× 墙钟与源时间轴位置；不变调拉伸的取舍见 §12） |
| A-B 循环 | P2 | 学习/练习场景（已落地：Alt+A/B 设置起止点、Alt+X 清除，仅对当前曲目当前播放周期有效） |
| 睡眠定时 | P1 | 到时淡出并暂停/退出（已落地：设置页 30/60/90/120 分钟，到点前 10 秒淡出并暂停） |
| 输出信息 | P2 | 采样率、位深、码率、声道展示（已落地：右键「歌曲信息」显示采样率/声道/比特率） |

**验收**：连续播放 100 次切歌无爆音；seek 到任意位置后时间显示与音频一致；设备切换后自动恢复播放。

### 3.2 曲库与元数据

| 功能 | 优先级 | 说明 |
| --- | --- | --- |
| 添加/移除音乐文件夹 | P0 | 支持多个根目录，递归扫描（已落地：设置页可增删扫描根目录，后台线程递归扫描） |
| 全量/增量扫描 | P0 | 按路径 + 文件大小 + mtime 判断变化（已落地：`--library-test` 覆盖） |
| 元数据读取 | P0 | 标题、艺术家、专辑、专辑艺术家、音轨号、碟号、年份、流派、时长（已落地：TagLib 读取真实标签，文件名启发式只补缺失字段） |
| 内嵌封面 | P0 | ID3 APIC、FLAC Picture、MP4 covr / Vorbis Picture；回退到 `folder.jpg` / `cover.jpg`（已落地） |
| 封面缓存 | P0 | 256px PNG 磁盘缓存 + 64 张解码 RGBA 内存 LRU（均已落地） |
| 搜索 | P0 | 歌曲/专辑/艺术家/歌单，支持中文与英文（已落地：搜索框与 Ctrl+F，10 万首实测 27 ms） |
| 排序/筛选 | P0 | 标题、艺术家、专辑、时长、添加时间、播放次数（已落地：歌曲页「排序」按钮循环切换专辑/标题/艺术家/时长/年份/播放次数/最近添加并持久化；带搜索词时保持命中优先级排序） |
| 专辑/艺术家页 | P0 | 专辑网格、专辑详情、艺术家详情（已落地：专辑页按艺术家/年份循环筛选（与搜索词叠加、仅会话内有效）、专辑详情含封面、艺术家详情含热门歌曲/专辑/全部歌曲；专辑网格改为手动分行以支持内容区滚动） |
| 文件监听 | P1 | 监听音乐目录变化，防抖后增量更新（已落地：ReadDirectoryChangesW 后台线程，静默 1.5 秒后请求增量补扫，跟随目录增删与扫描深度切换重建句柄，`--library-test` 覆盖） |
| 最近添加/最近播放 | P1 | 首页快捷入口；最近播放已接真实播放历史（含播放次数）（已落地：首页「最近播放」「最近添加」卡片与快捷入口） |
| 缺失文件处理 | P1 | 标记不可用，支持重新定位（已落地：琥珀色标记 + 右键「重新定位…」改路径，同步歌单/历史/队列） |
| 标签编辑 | P2 | 单曲标题/艺术家/专辑/封面修改，写回文件（已落地：右键「编辑标签…」改标题/艺术家/专辑/专辑艺术家/流派/年份/音轨号/碟号并写回文件，封面可更换（PNG/JPG）或移除；`--library-test` 覆盖写回、往返与封面更换/移除） |
| 重复歌曲检测 | P2 | 按音频指纹或标题+时长提示（已落地（标题+艺术家+时长分组）：设置页显示组数并可查看分组路径，`--library-test` 覆盖分组逻辑） |
| 智能歌单 | P2 | 按规则自动生成（年代、流派、播放次数等）（已落地：流派包含/艺术家包含/播放次数至少/年份至少/最近添加天内五种规则实时生成，存储层拒绝手动增删） |

**验收**：1 万个文件首次扫描期间 UI 可操作；扫描中断后重扫不重复入库；删除文件后曲库能清理或标记。

### 3.3 队列、歌单与历史

| 功能 | 优先级 | 说明 |
| --- | --- | --- |
| 播放队列 | P0 | 当前队列、下一首预览、清空、拖拽排序（已落地） |
| 立即播放/下一首播放 | P0 | 右键菜单与快捷操作（已落地） |
| 用户歌单 | P0 | 新建、重命名、删除、增删歌曲、拖拽排序（已落地） |
| 收藏 | P1 | “我喜欢的音乐”内置歌单（已落地） |
| 播放历史 | P1 | 最近播放、播放次数、上次播放位置（已落地） |
| M3U/M3U8 | P1 | 导入/导出（已落地：UTF-8+BOM、相对路径读写、GBK 兼容、缺失统计、EXTINF 标题与时长） |
| 随机算法 | P0 | 不放回随机；开启随机后“上一首”按历史回退（已落地） |
| 播放恢复 | P0 | 启动时恢复上次队列、歌曲、进度、音量、模式（已落地） |
| 撤销删除 | P2 | 歌单移除歌曲后的短时撤销（已落地：Ctrl+Z 撤销最近一次队列/歌单移除与删歌单） |
| 智能歌单 | P2 | 与 3.2 共用规则引擎（已落地，见 3.2） |

**验收**：重启应用后队列与进度恢复；随机播放一轮内不重复；歌单增删改立即持久化。

### 3.4 界面（vgui）

| 功能 | 优先级 | 说明 |
| --- | --- | --- |
| 主窗口布局 | P0 | 侧边栏 + 内容区 + 底部播放栏（已落地：三段式布局与 88px 播放栏） |
| 页面 | P0 | 首页、歌曲、专辑、艺术家、歌单、队列、设置（已落地：七页导航及扫描结果页） |
| 基础控件 | P0 | 按钮、图标按钮、滑块、进度条、文本框、列表、表格、滚动条、下拉框、开关、标签页、对话框、右键菜单、提示气泡（已落地：vgui 控件集全部接入） |
| 列表虚拟化 | P0 | 10 万行只渲染可视区域（已落地：vgui 虚拟列表只实例化可见行，10 万首滚动稳定 60fps） |
| 多选与快捷键 | P0 | Ctrl/Shift 多选、空格播放暂停、方向键、Ctrl+F 搜索（已落地：歌曲页/队列页/歌单详情支持多选，右键菜单批量播放、加入下一首/队列、加入歌单、收藏、复制路径与移除，批量移除可一次撤销） |
| 主题 | P0 | 暗色/亮色，主题 token 化（已落地：八套配色主题（含高对比）+ 自定义主题，token 化，设置页或 Ctrl+T 循环并持久化） |
| 高 DPI | P0 | 100%–200% 缩放，跨显示器 DPI 变化（已落地） |
| 动画 | P1 | 页面切换、悬停、进度、频谱平滑；尊重“减少动画”设置（已落地：页面切换时内容区 180ms 淡入，开启「减少动画」后跳过） |
| 自绘标题栏 | P1 | 无边框窗口 + 自绘最小化/最大化/关闭；处理 Snap 布局限制（决定不做，用原生标题栏，见 §12） |
| 全屏播放页 | P1 | 大封面、歌词、频谱、背景模糊（已落地：封面放大铺满舞台 + 主题底色罩层） |
| 系统托盘 | P1 | 最小化到托盘、托盘菜单控制播放（已落地：设置页「播放」开关默认关，开启后点最小化按钮隐藏窗口、播放继续，托盘菜单「显示主窗口」恢复；顺带修复托盘回调与 SDL 消息钩子 userdata 错位） |
| 迷你播放器 | P2 | 置顶小窗（已落地：播放栏「迷你」按钮开独立置顶小窗，含上一首/播放暂停/下一首与进度拖动，窗口关闭按钮只隐藏） |
| 无障碍 | P2 | UIA 暴露、屏幕阅读器、高对比度（已落地：vgui Windows UIA 后端主窗口启用并逐帧刷新；另有「高对比」主题（纯黑底白字黄强调）供低视力使用） |
| 自定义主题 | P2 | 用户主题包（已落地（单文件版）：数据目录 `themes/custom.json` 写 11 个颜色字段，重启后多一套「自定义」主题并可保存选择） |

**验收**：不同 DPI 下无模糊/错位；键盘可完成主要操作；列表滚动稳定 60 FPS；窗口缩放布局不破。

### 3.5 歌词与可视化

| 功能 | 优先级 | 说明 |
| --- | --- | --- |
| LRC 歌词 | P1 | 同名 `.lrc` 文件，时间轴高亮、自动滚动、偏移校准（已落地：歌词页滑杆 ±2000ms、正值提前、随会话保存，页面高亮/逐字进度/点击跳转与桌面歌词同口径） |
| 内嵌歌词 | P1 | 已实现：没有可用的同名歌词文件时读音频标签；纯文本不生成时间轴 |
| 全屏歌词 | P1 | 大字号、当前行居中、渐变过渡（已落地：`L`/`F11`/点封面进入，当前行放大高亮、上下渐隐、平滑滚动，封面模糊背景） |
| 频谱可视化 | P1 | FFT 频谱柱，对数频段，平滑/峰值保持（已落地：真实音频 2048 点 Hann FFT、64 个对数频段、按可听时间取帧对齐、峰值保持与平滑衰减，`--spectrum-test` 覆盖） |
| 波形进度条 | P2 | 已实现：后台生成当前曲目峰值，拖动预览时间，松手跳转 |
| 桌面歌词 | P2 | 独立置顶透明窗口（已落地：可拖动置顶浮层，与歌词页同步高亮/逐字进度） |
| 逐字歌词 | P2 | 增强 LRC 与本地 KRC，歌词页和桌面歌词共用逐字时间轴（已落地） |

**验收**：歌词与播放进度误差 < 100 ms；seek 后歌词立即跳转；频谱不阻塞音频线程。

### 3.6 系统集成（Windows）

| 功能 | 优先级 | 说明 |
| --- | --- | --- |
| 媒体键 | P1 | 播放/暂停、上一首、下一首（已落地） |
| SMTC | P1 | 系统媒体控制中心显示封面、标题、进度（已落地：Windows 媒体浮层与锁屏同步封面/标题/进度，面板按钮可控制播放） |
| 单实例 | P1 | 二次启动转发文件参数到已有窗口（已落地：转交文件并唤醒已有窗口） |
| 文件关联 | P1 | 安装时注册；双击文件播放（已落地（设置开关式注册）：设置页「播放」卡开关写 HKCU ProgID `music.audio` + 受支持扩展名，双击经单实例转交打开；`--assoc-test` 覆盖注册表往返并恢复原值） |
| 拖拽导入 | P0 | 文件/文件夹拖入窗口（已落地：整窗接收资源管理器拖拽，音频加入队列播放、文件夹加入扫描目录） |
| 防休眠 | P1 | 播放期间阻止系统睡眠（已落地：播放中调用 `SetThreadExecutionState` 阻止系统休眠，暂停/停止恢复） |
| 窗口状态记忆 | P1 | 位置、大小、最大化、页面（已落地：页面序号随会话保存、启动恢复，歌词页存其返回页） |
| 开机启动 | P2 | 设置项（已落地：设置页「播放」卡片开关，写当前用户注册表 Run 项指向当前 exe） |
| 全局快捷键 | P2 | 自定义组合键（已落地：设置页五动作可录制新组合并持久化，缺省 Ctrl+Alt+Space/←/→/↑/↓，RegisterHotKey 注册、被占用仅该项留空缺并记日志） |
| 任务栏缩略图按钮 | P2 | 播放/暂停/下一首（已落地：ITaskbarList3 缩略图栏上一首/播放暂停/下一首三键，图标随播放状态切换） |

### 3.7 设置、数据与运维

| 功能 | 优先级 | 说明 |
| --- | --- | --- |
| 设置页 | P0 | 曲库、播放、音频、外观、快捷键、关于（已落地：六张设置卡片） |
| 配置持久化 | P0 | JSON 配置文件，原子写入（已落地：`playback.json` 原子写入 + `.bak` 备份） |
| 曲库持久化 | P0 | **单个 JSON 文件**（nlohmann-json），原子写入 + `.bak` 备份，`schema_version` 版本演进；不引入 SQLite（已落地：单个 `library.json`，`schema_version` 演进，不引入 SQLite） |
| 日志 | P0 | 滚动日志，崩溃时保留上下文（已落地：数据目录 `logs/music.log`，1 MiB 轮转保留一份；启动/扫描落盘/音频初始化失败/退出有记录，`--log-test` 覆盖轮转） |
| 崩溃转储 | P1 | Windows MiniDump（已落地：未处理 SEH 与 `std::terminate` 写 `%APPDATA%\music\MusicPlayer\dumps\` Minidump，`--crash-test` 覆盖） |
| 备份/恢复 | P2 | 导出歌单与设置（已落地：设置页导出/导入 `library.json` + `playback.json` 到所选文件夹，导入确认后覆盖并重新载入） |
| 便携模式 | P2 | 配置与曲库 JSON 放在程序目录（检测 `portable.flag`；已落地） |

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
| 队列 | 当前播放、接下来、历史；拖拽调整（已落地：队列页「历史」区显示当前之前的已播放段（最近 10 首），可折叠默认收起、点标题展开，双击跳回该曲播放） |
| 全屏播放 | 大封面、歌词/频谱切换、背景模糊 |
| 设置 | 曲库目录、扫描、音频输出、EQ、外观、快捷键、关于 |

### 4.3 关键交互

- 双击歌曲：替换当前队列并从该曲开始播放。
- 右键歌曲：播放、下一首播放、添加到队列、收藏 / 取消收藏、加入任意歌单、从队列 / 歌单移除、复制文件路径、歌曲信息（已实现，见 `VguiHost.cpp` 的 `open_track_menu`）。
- 拖拽歌曲到队列/歌单：追加或插入到指定位置。
- 拖拽文件/文件夹到窗口：导入并播放；拖到歌单则加入歌单。
- 点击底部封面：展开全屏播放页。
- 搜索框：`Ctrl+F` 聚焦，`Esc` 清空，结果分组显示。
- 进度条：悬停显示时间，拖动实时预览，松开后 seek。
- 多选（已实现）：`Ctrl+Click` 切换，`Shift+Click` 范围，`Ctrl+A` 全选，行内 `Space` 切换当前行选区；菜单动作在选区多于一行且右键行位于选区内时整批执行。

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
| `F11` | 全屏播放页开关（与 `L` 相同） |

> 已实现：`Space` / `Ctrl+←→` / `←→` / `↑↓` / `M` / `L` / `F11` / `Ctrl+O` / `Ctrl+T` / `Ctrl+F` / `Ctrl+L` / `Esc` / `Ctrl+Q`，见 `VguiHost.cpp` 的 `on_key`。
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
| 解码 | dr_mp3 / dr_flac / dr_wav / stb_vorbis / opusfile | 按格式选用，控制 seek、gapless、DSP 链路 |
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

#### 5.3.1 MIDI 算法合成与调音（2026-12-14）

算法合成是 MIDI 唯一渲染后端，音色库路径已从代码与原型工具中整体移除。`MidiBackend.h` 定义 `IMidiRenderer`（open/read/seek/total_frames/close）与 `MidiConfig { tuning }`，`AlgoMidiRenderer` 是唯一实现，由 `create_midi_renderer()` 创建；没有动态加载、`LoadLibrary`、`midi-runtime/` 或任何音色文件。配置链路为 UI → `PlaybackStore`（`midi_tuning`）→ `AudioEngine::set_midi_config` → worker 线程在每处 `Decoder::prepare()` 前下发。旧配置的 `midi_backend` 键读取时忽略、保存时移除。

算法按 GM program/8 映射 16 族（通道 10 为鼓组），每音一个 voice 保存相位/起始帧/抬键帧/力度，渲染时叠加谐波、套 ADSR 与一阶低通，曲末统一淡出；纯公式合成没有音色加载。`AlgoMidiRenderer::update_tuning` 支持调参热更新。

**状态快照 seek + 快速状态重建（2026-12-15）**：早先 MIDI seek 一律 `reset()` 后从头 `pull()` 丢弃 `[0, target)`，缓存未写满时跳到 4 分钟曲子的中点要重放两分钟合成（实测约 24 秒）。第一轮加了每 5 秒（`kSnapshotIntervalFrames = 5 × 48000`）的状态快照：块末记录 `frame / event / released / channels[16] / voices[64]`，voice 相位与噪声种子深拷贝；seek 取 `frame ≤ target` 的最近快照恢复。但发布后用户实测仍要十几秒——根因是**冷启动时目标处还没有快照**，seek 仍逐帧合成 `[0, target)` 的音频再丢弃，耗时与跳转距离成正比。

第二轮改为 `fast_advance(target)`：seek 只调度事件并闭式重建声部状态，不再合成被丢弃的音频。要点：

- 事件循环按帧 `dispatch`，用当前帧作为 note_on/off 帧号；事件前先 `retire()` 掉已过 release 的 voice，避免声部池被占满导致新音被错误抢占。
- 曲末释放在 `end_frame` 而非目标帧发生，尾音包络才正确。
- 非鼓声部相位闭式计算：`phase = 2π·f0·h·sign·elapsed (mod 2π)`，`f0` 取当前 bend 与律制；低通状态直接取稳态 `filtered = sum`（避免跳转后滤波起振）；鼓组主频用指数扫频积分闭式近似，噪声种子保留。
- 复杂度从 O(目标帧 × 声部 × 谐波) 降为 O(事件数 + 声部 × 谐波)，与距离无关。快照命中时只调度最近 5 秒事件。

快照仍保留（把需调度事件压到一个间隔内），seek 必须走 `reset_state()` 而非 `reset()`——后者清空后续已建快照，导致连续跳转反复从头。快照只增不删、上限 512；`update_tuning()` 清空并把下个记录点设为当前帧 + 间隔。诊断 `snapshot_count()` / `last_seek_replayed_frames()`。

**取舍**：`fast_advance` 的相位起点与顺序播放不同，seek 不再逐样本一致；音符/频率/包络/音量正确，用 RMS + 过零密度（`AudioSignature`）校验。实测 `E:\midi\onestop.mid`（247.9 秒 / 12463 事件）冷启动跳中点：线性 24.6 秒 → seek **1.4 ms**（Release；Debug 8.9 ms），`sig=ok`（rms 0.3229→0.3227，zcr 相同）。预热后再跳中点 0.119 ms。`MidiTuning` 定义 16 族 × 11 项音色参数与 A4/律制/总音量；当前每族可配组合约 10^22.4 种。

自测 `--midi-tune-test` 覆盖参数边界、律制差异、渲染确定性、族间/参数间音频差异、JSON 往返和 16 个 WAV 产物；`--midi-algo-test` 覆盖真实 SMF 渲染、seek 回曲首逐样本一致、目标处 seek 音频特征一致、调音改变声音、Decoder 全程无外部依赖，并构造跨两个快照间隔的长 MIDI 断言（快照数 ≥ 2、快进帧数 ≤ 一个间隔、RMS/过零密度与线性渲染一致）。`--midi-seek-bench <路径>` 实测任意 MIDI 的中段 seek 耗时、快进帧数、音频特征，并单独测冷启动直接跳中点的耗时与特征一致性。`--midi-demo-test` 用 4 小节多声部示范 MIDI 生成 `out/midi-demo/demo.mid` 与 `algorithm.wav`（归一化到 -1 dBFS）。旧标志 `--midi-backend-test` / `--midi-ab-test` 保留为兼容别名。

**发行决策（2026-12-14）**：用户 A/B 试听后确认算法音色可接受，音色库代码随即移除。发布包只有 exe + 文档 + 许可证，不再有可选后端、自备运行时、SF3 SHA-256 或 Gervill 权利链问题；MIDI 发行阻塞解除。算法音色是公式合成，听感偏电子，钢琴独奏类会明显区别于采样——这是已接受的取舍。缓存接入后产品侧的冷首播与任意 seek 延迟已由整曲 PCM 缓存解决，不再有外部音色加载路径。

#### 5.3.2 整曲 PCM 缓存（2026-12-14）

FLAC / MP3 / MIDI 首次播放时由后台线程全速解码整曲，写入 `hz::mfile_t` 内存映射的缓存文件；播放线程只读映射。`PcmCache::State` 是每 Decoder 一份的游标，`CacheFile`（映射 + 解码线程）按 key 共享，后台解码器关闭自身缓存避免递归。header 64 字节记录 magic/版本/采样率/总帧数/`written`/key，数据区为交错 float32 立体声；`written` 仅在整曲写满时置 `total_frames` 供跨进程探测，播放读取改由 `ranges`（已合并的有序帧区间，mu 保护）判定，未就绪时等条件变量。

- **seek O(1)**：缓存命中后只改游标，不再线性解码 MP3、也不再从头重放 MIDI 事件。
- **优先解码播放头后方**：后台未解完时 `State::seek()` 把帧号写进 `priority_request`；worker 在块边界 exchange 后重新定位源解码器，先解 `[frame, total)`，再 `seek(0)` 补 `[0, frame)`。期间再次 seek 会重设起点，已完成区间保留；已解码量按合并区间统计，不会因重复解码虚增。worker 每次重定位源解码器都受益于 MIDI 渲染器的快速状态重建（见 5.3.1）：seek 只调度事件 + 闭式重建声部，不再逐帧合成被丢弃的音频，冷启动跳到中段从十几秒降到毫秒级。
- **边解码边播**：后台领先播放位置，首播无需等整曲解完；失败时置 `failed`，读线程回退到独立流式 Decoder，缓存不成为播放阻塞点。
- **UI 解码进度**：`Decoder::pcm_decode_ranges()` 把区间归一化到 0..1，`AudioEngine::Snapshot::decoded_ranges` 每帧带到 UI；进度条 `draw_waveform` 在轨道底部按区间画半透明矩形，后台推进时请求重绘。色带端点按**控件整条宽度**映射（`x + fraction * w`），与灰色滑轨等长。曾复用滑块的 `value → 滑钮中心` 映射，两端各短一个 `knob_radius`，截图里色带比滑轨短一截；改为整宽映射后对齐。
- **key**：源路径 + 文件大小 + 修改时间；MIDI 另含影响声音的调音字段（A4/律制/总音量/16 族 × 11 参数），改调音即失效。
- **单曲槽位**：换曲时先析构无人播放的旧 `CacheFile`（unmap + join，必须在锁外、非 worker 线程），再删其文件；退出程序时保留最后一个缓存供重启命中。目录只解析一次——`SDL_GetBasePath/GetPrefPath` 非线程安全，后台线程与主线程并发调用会死锁。
- 缓存目录：便携模式 `data/pcm-cache/`，否则 `playback.json` 同级的 `pcm-cache/`。
- **显式关停**：`PcmCache::shutdown()` 在 `AudioEngine::shutdown()` 末尾调用，把全局槽位摘下后在锁外析构（join worker + unmap），不删文件。避免把 `CacheFile` 的析构留给全局静态析构阶段——CRT/SDL 已开始收尾时再做线程 join 与映射释放可能触发堆损坏。`--exit-stress-test <文件>` 反复在解码中关停引擎，最后调用 `SDL_Quit()` 覆盖 GUI 真实退出路径。
- **SDL 路径所有权**：`SDL_GetBasePath()` 返回 SDL 内部缓存的 `const char*`，由 `SDL_Quit()` 统一释放，调用方不得 `SDL_free`；需要调用方释放的是 `SDL_GetPrefPath()` 返回的 `char*`。`storage_dir()` 曾对前者多调一次 `SDL_free`，CRT 在 `SDL_QuitFilesystem()` 里检测到双重释放并断点（`free_dbg` → `real_free` → `SDL_free_REAL`）。栈现场确认后移除该调用；同时把 `from_utf8()` 改为按 UTF-8 字节构造 `fs::path`，与其它模块一致，修复中文用户名目录下的路径乱码隐患。

自测 `--pcm-cache-test` 覆盖首次建缓存、解码区间覆盖整曲、二次命中逐样本一致、seek 后 PCM 与顺序读一致且耗时 < 50 ms、改调音触发新缓存。长曲验证：`--audio-test` 除打印 seek 位置和 `decoded ranges` 外，对 4 分 28 秒 MP3 与 5 分钟 MIDI 的中段 seek、优先区间、尾部自然结束均通过；5 分钟 MIDI 冷缓存在 50% 处 seek 后区间为 `[0-0.182] [0.500-0.505]`，证实播放头后方先解码。该自测原先固定等待 8 秒判结束，对长曲不成立，现改为中段 seek 后再跳到尾部 2 秒处判定，超时放宽到 15 秒。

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
- **国际化（i18n）**：中英双语。复用 vgui 内置字符串表（`vgui_context_set_string` / `set_language`）：以中文原文为 key，`src/i18n/I18n.cpp` 登记英文译文；中文模式把语言设为空串（key 原样显示），英文模式设为 `"en"`（查表，未命中回退 key）。这样漏翻的文案不会破版，图标字形/用户数据（歌名等）天然原样显示。UI helper（`add_label` / `add_*_button`）统一翻译静态文案；动态文案在拼接点用 `tg()` / `tgf()` 逐段翻译，中文标点在英文下换半角。语言偏好存 `PlaybackStore`（`playback.json` 的 `language`）；切换时 `i18n::apply()` 后复用主题切换的 `pending_ui_rebuild` 整树重建——**注意 `set_text()` 的缓存必须存原文并与原文比较**，文本没变就不触碰控件，否则切页后访问已销毁控件会崩溃。
- **自定义控件**：封面、频谱、歌词、进度条等通过 vgui C API 或 `VGUI_CUSTOM` + OVG 绘制实现。
- **字体**：使用 vgui/OVG + HarfBuzz + Fontconfig，启动时注册中文回退链；字体文件随安装包分发，避免依赖系统差异。
- **高 DPI**：遵循 vgui 的 `ui_scale`，布局用逻辑像素；窗口尺寸变化时同步 `vgui_context_set_size()`。
- **系统交互**：文件选择用 vgui 的 `file_dialog.h`；拖拽用 SDL3 `DROP_FILE` 事件接入 vgui 的 drop 流程。

#### 视觉规范（v1）

- 8 px 间距网格；圆角 8/12 px；底部播放栏高 88 px；侧边栏宽 220 px。
- 注：播放栏高曾按 92 px 实现（容纳封面 + 两行文本的富余），2026-12-20 已按设计稿回退 88 px（`VguiHost.cpp` 的 `kPlayerBarH`），布局冒烟覆盖宽窄窗口。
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
- 结果分组（已实现，M4 第六刀）：命中较多时按「精确匹配」+ 专辑分组显示，组内按碟号 / 音轨号排序；命中较少时平铺，不支持按歌曲/专辑/艺术家/歌单分别限条展示「查看全部」。
- 输入防抖 150 ms（已实现）：停顿或回车后在帧循环中 `apply_search()` 同步过滤并重建列表、显示命中数；不走后台线程，10 万首实测约 27 ms（见 README）。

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
- 写入顺序与失败边界见[曲库备份轮换](decisions/library-backup-rotation.md)：先原子替换主文件，再发布经过校验的上一份主文件为 `.bak`。主替换失败保留原主和原备份；装载时主文件损坏可回退 `.bak`，拒绝用旧版本覆盖可识别的新版主文件。
- 后台线程负责扫描、序列化与落盘，结果通过 `pending_` 交给主线程 `consume_dirty()` 应用；
  主线程查询只读内存数据，无数据竞争。
- 专辑 / 艺术家不落盘，加载后由 `tracks` 聚合得出，避免冗余与不一致。

#### 播放数据（独立 JSON，已落地）

歌单、播放历史、播放现场不写进 `library.json`，单独存放在同目录的 `playback.json`。理由：曲库文件可达数万首、体积以 MB 计，而播放进度每几秒就变一次；拆开后高频写入只涉及几十 KB，也便于单独备份。

```json
{
  "schema_version": 1,
  "saved_at": 1793931427,
  "playlists": [
    { "id": 1, "name": "我喜欢的音乐", "favorite": 1,
      "created_at": 1793931427, "tracks": ["/music/a.mp3"] }
  ],
  "history": [
    { "path": "/music/a.mp3", "title": "A", "played_at": 1793931427, "play_count": 3 }
  ],
  "session": {
    "queue": ["/music/a.mp3", "/music/b.flac"],
    "current_index": 0, "position_ms": 42000.0, "volume": 0.8,
    "shuffle": 0, "repeat": 2, "muted": 0
  }
}
```

- 歌单只存 UTF-8 路径数组，不存元数据副本；曲库里找不到的文件标题回退文件名，仍可播放。
- 历史以数组头部为「最近播放」，按路径去重并累加 `play_count`，上限 200 条。
- 内置 `favorite=1` 的收藏歌单自动创建、不可重命名或删除；普通歌单可新建 / 重命名 / 删除 / 增删曲目。
- 写入沿用与曲库相同的原子替换 + `.bak` 回退；结构变化立即写，播放现场每 5 秒节流写并在退出时强制写。冒烟测试不写用户数据。
- `session.repeat` 写 0 / 1 / 2（关 / 列表循环 / 单曲循环），旧文件的 `1` 读成列表循环；结束态保存的进度按 0 处理，避免下次「继续」直接跳到结尾。
- 启动恢复队列 / 当前曲目 / 音量 / 随机 / 循环模式，**不自动出声**；按播放键从保存的 `position_ms` 继续，手动切歌从头播放。
- 单曲循环原地重播且不重复记播放历史；队列 / 歌单拖拽排序通过 vgui 行拖拽 + 同一列表的 drop target 实现，落点用命中测试二分出行带后判断上/下半。
- 随机播放由 `PlayQueue` 维护「本轮已播放」标记与历史栈：一轮内不重复，上一首按历史回退，队列结构变化时重置。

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
| 歌单 / 播放历史 / 播放现场 | `%APPDATA%\music\MusicPlayer\playback.json`（与 `library.json` 同级；便携模式 `.\data\playback.json`） |
| 封面缩略图缓存 | `%APPDATA%\music\MusicPlayer\covers\`（与 `library.json` 同级；便携模式 `.\data\covers\`） |
| 日志 | `%LOCALAPPDATA%\MusicPlayer\logs\` |
| 崩溃转储 | `%LOCALAPPDATA%\MusicPlayer\crash\` |
| 歌词 | 与音频同名的 `.lrc` / `.krc`，或内嵌标签 |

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
│  │  ├─ PlayQueue.h/.cpp        # 播放队列 + 随机播放状态（已落地）
│  │  └─ PlaybackStore.h/.cpp    # 歌单 / 历史 / 播放现场 JSON（已落地）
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
- 依赖目标：`SDL3::SDL3`、`vgui::vgui`、`nlohmann_json::nlohmann_json`、`TagLib::tag`（静态，需先 `find_package(ZLIB)` 解析 `ZLIB::ZLIB`）；`stb_vorbis` 随 stb 头文件直接编译，无链接目标；Opus 走 `OpusFile::opusfile`（头文件在 `include/opus/opusfile.h`）。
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
| TagLib 2.0 | `LGPL-2.1-only OR MPL-1.1` | 双许可、二选一。本项目按 **MPL-1.1** 静态链接：附 MPL 文本 + 注明源码出处即可，不需要提供可重链接目标文件 |
| FreeType 2.14 | `FTL OR GPL-2.0-or-later` | **必须按 FTL 使用**（选 GPL 会传染整个静态链接的 exe），并在文档里写 FTL 致谢原文 |
| nlohmann-json | MIT | 友好（header-only） |
| dr_libs / stb / kissfft | Public Domain / MIT / BSD | 友好 |
| stb（stb_vorbis） | Public Domain / MIT | 友好，header-only |
| opusfile | BSD-3-Clause | 友好，静态链接无需额外义务 |
| libopus / libogg | BSD-3-Clause | opusfile 的传递依赖，同上 |
| Noto Sans SC | OFL-1.1 | 随包分发许可文本 |
| Lucide | ISC | 友好 |

> 完整清单、义务分析与发布检查清单见 [`docs/third-party-licenses.md`](third-party-licenses.md)；许可证全文用 `bash tools/collect-licenses.sh` 收集到 `dist/LICENSES/`。结论是静态链接 + MPL-1.1 分支即可发布，无需动态链接 TagLib。

---

## 7. 里程碑

> 按 1 名熟悉 C++/SDL 的开发者全职估算，含自测与修复；实际以验收标准为准。
>
> **当前进度（2026-11-05）**：M0 完成；M1 音频内核完成（WAV/MP3/FLAC、播放/暂停/seek/音量、无头测试）；M2 基本完成（主窗口、七页导航、三段式播放栏、曲目右键菜单、键盘快捷键、明暗主题切换、exe 图标；播放控制接通真实音频）。
> **M3 第一刀（2026-11-06）**：曲库后端（Track/LibraryService）落地，顶栏「扫描曲库」接 `vgui::select_folder` 后台递归扫描；歌曲/首页/专辑/艺术家页改为真实数据（文件名启发式元数据 + 解码器读真实时长），双击/右键菜单走真实路径播放。当时为内存存储。
> **M3 第二刀（2026-11-06）**：持久化方案定为 **JSON 文件替代 SQLite**。`LibraryService` 增加 `load/save`（nlohmann-json、`schema_version`、原子写入 + `.bak` 回退），默认 `%APPDATA%\music\MusicPlayer\library.json`，支持 `portable.flag` 便携模式；扫描改为 `path + size + mtime` 增量判断（未变化跳过解码），目录不可达时保留记录并标记 `missing` 而非清空曲库；后台线程完成扫描/序列化/落盘，结果经 `pending_` 由主线程 `consume_dirty()` 应用，无数据竞争。统一 UTF-8 路径（`u8string()`）修复中文路径。启动自动恢复曲库，设置页显示曲目数与数据文件位置。`--library-test <dir>` 覆盖 JSON 往返、增量、目录不可达保护。
> **M3 第三刀（2026-11-06）**：接入 **TagLib 2.0** 读取真实标签（标题/艺术家/专辑/专辑艺术家/流派/年份/音轨号/碟号/时长/采样率/声道/比特率），文件名启发式降级为只补空缺字段；`audio/Decoder` 增加 **OGG Vorbis** 分支（`stb_vorbis`，FILE* 流式 + `_wfopen` 中文路径 + seek/时长），曲库扩展名加入 `.ogg` / `.oga`。`--library-test` 增加元数据覆盖率断言；ffmpeg 生成带中文标签的 MP3/FLAC/OGG/WAV 样本，四种格式解码、中文路径播放、JSON 往返与 UI 冒烟均验证通过。
> **M3 第四刀（2026-11-06）**：落地**封面提取与缩略图缓存**。新增 `src/library/CoverArt.{h,cpp}`：TagLib `complexProperties("PICTURE")` 跨格式统一读取内嵌图片，回退同目录 `cover.jpg` 等；stb_image 解码、居中裁方、stb_image_resize2 缩到 256×256、stb_image_write 写 PNG；缓存名按 `path+size+mtime` 哈希（纯 ASCII，中文路径安全），无封面写 `.none` 哨兵。`Track.cover` / `AlbumRef.cover` 随 JSON 持久化，专辑封面取第一首带图曲目。UI 用 `PANEL + VGUI_IMAGE` 显示专辑卡与播放栏 52×52 封面，纹理按 key 跨主题重建复用；无封面回退哈希底色 + 程序化 ♪ 纹理。`--library-test` 增加 256×256 缓存、JSON 往返、增量不重复生成、中文 sidecar 回退断言。UI 截图实测：带内嵌封面的 MP3/FLAC 在首页专辑卡与播放栏正确显示彩条封面，无封面专辑显示 ♪ 占位。
> **M4 第一刀（2026-11-06）**：歌单 / 播放历史 / 播放现场恢复落地。新增 `src/playback/PlaybackStore.{h,cpp}`（独立 `playback.json`，原子写 + `.bak` 回退 + `schema_version`），内置「我喜欢的音乐」不可删；歌单支持新建 / 重命名 / 删除 / 增删曲目 / 收藏，曲目右键可平铺加入任意歌单；首页「最近播放」显示真实历史（次数与时长）并可点击播放；队列页显示真实标签、下一首预览、清空 / 另存为歌单；歌单页双栏列表与工具栏。启动恢复队列 / 进度 / 音量 / 随机 / 列表循环（默认不自动播放，按播放键从上次位置继续），播放现场每 5 秒与退出时落盘。`PlayQueue` 增加不放回随机、上一首历史回退、列表循环；`--store-test` 覆盖 CRUD / 中文往返 / 历史上限 / 会话恢复 / `.bak` 回退 / 版本拒绝 / 随机队列。端到端截图实测首页、歌单页、队列页、右键菜单与新建歌单对话框均正常，便携模式测试文件已清理。
> **M4 第三刀（2026-11-06 傍晚）**：撤销移除 + 扫描线程池 + 搜索防抖。
> - **撤销移除**：`Ctrl+Z` 回退最近一次移除，只保留一条（连续误删概率低，撤销栈不值当）。队列曲目用 `PlayQueue::insert(index, path)` 原位放回；歌单曲目用新增的 `PlaybackStore::insert_track(id, index, path)`（重复则拒绝，越界追加）；删除歌单用 `PlaybackStore::restore_playlist(Playlist)` 整份恢复原 id / 名称 / 曲目顺序，并把 `next_id_` 抬到 `id+1` 防止后续新建撞号。队列页与歌单页提示行、删除确认框都写明了快捷键。
> - **扫描线程池**：`run_scan` 拆成「串行枚举 + stat 建任务表」→「线程池读标签 + 生成封面」→「按任务顺序归并统计」三段。未变化文件不再调 `covers_.ensure`（key 只由 path+size+mtime 决定，直接沿用旧 `cover`），增量扫描从「每首 2 次 stat」降到 0 IO。`CoverCache` 三个计数器改 `std::atomic`；`MUSIC_SCAN_THREADS` 可强制线程数。160 首带内嵌封面 MP3：串行 8.6s / 2 线程 4.7s / 4 线程 3.0s。
> - **搜索防抖**：`on_search_text` 只写 `search_pending`，帧循环里停顿 150ms 才 `apply_search()`（回车立即生效、清空立即生效），避免每敲一键重建整张列表。结果按「标题 → 艺术家 → 专辑」命中优先级 `stable_sort`，标题下方显示命中数。顶栏新增「清除」按钮（`Esc` 在输入框内会被控件吃掉，光靠快捷键清不掉）。
> - 顺手修：歌单左侧列表原来只能双击切换（`vgui_list_on_activate`），改为 `vgui_list_on_select` 单选即切换详情；歌单页移除/删除提示改为短文案（原「（Ctrl+Z 可撤销）」被状态栏截断）。
> - 还原了 vgui 子模块里遗留的 `[down]/[up]/[sdl]` 调试打印（每次点击都刷 stderr）。
> - 实测（便携模式截图）：歌单移除 → `Ctrl+Z` 原位恢复、队列移除 → `Ctrl+Z` 恢复、删除歌单 → `Ctrl+Z` 整份恢复（4 首、选中态、id 都对）；搜索 `og` 命中 1 首并显示提示，清除按钮复位。回归全绿：`--store-test`（新增 `insert_track` / `restore_playlist` 断言）、`--library-test out/tag-samples`、`--library-test out`、四种格式 `--audio-test`、`--smoke-test`。
> **M4 第四刀（2026-11-06 傍晚续）**：封面纹理 LRU + `missing` 曲目 UI 提示。
> - **封面纹理 LRU**：`Shell` 的 `cover_textures` 从 `map<key, texture*>` 升级为带 `used`（递增时钟）/ `epoch`（重建轮次）的结构。每次 `rebuild_content` 先 `++cover_epoch`，建完页面再 `trim_cover_textures()`：只回收 `epoch != 当前轮`（本轮没请求 = 新树里没有引用）且不等于 `pinned_cover` 的条目，按 LRU 顺序裁到 64 张（约 16 MiB）。回收点必须在页面建完之后而不是之前——否则本页需要的封面会被当成陈旧条目删掉，切回专辑页就要重解一堆 PNG。播放栏封面不在内容区、不参与重建，用 key 单独钉住，否则 `player_cover` 会指向已销毁的纹理。
> - 设置页「曲库」卡片显示「封面纹理缓存 N 张 · 上限 64 张 · 已回收 K 张」；设置页自身不画封面，构建前先结算一次，数字才和实际一致。
> - 冒烟测试新增 `MUSIC_UI_STRESS=1`：在专辑 / 歌曲 / 歌单 / 设置之间每 3 帧切一次页，退出时打印 `cover textures N (limit 64) evicted M`。150 张不同专辑的测试库跑 60 帧：稳定在 64 张、累计回收 430 张、无崩溃。
> - **`missing` 曲目提示**：`display_detail()` 对缺失曲目追加「· 文件缺失」，新增 `mark_missing_row()` 把行文字染成琥珀色（`kMissing = 0xFFE0A33C`，不随主题变化）并挂 tooltip 显示完整路径；歌曲页 / 队列页 / 歌单详情三处列表都接上。`play_queue_index()` 遇到缺失记录直接提示「文件缺失，无法播放：<标题>」并返回，不改当前项——否则播放栏会显示在放却没声音。设置页统计「其中 N 首文件缺失」。
> - 实测（便携模式截图）：手改 `library.json` 把 3 首标 `missing`，歌曲页 / 队列页三行变琥珀色且带「· 文件缺失」，双击播放提示正确、播放栏仍是「未在播放」，设置页显示 3 首缺失；专辑页 150 张封面在 86 张被回收后重新载入，截图与首次渲染**逐字节相同**（`md5sum` 一致），证明回收 + 重载链路无残留。

> **M4 第五刀（2026-11-06 傍晚续）**：M3U8 相对路径导出 + `missing` 曲目重新定位。
> - **相对路径导出**：`write_m3u8` 增加 `relative` 参数（默认开）与 `M3uEntry`（路径 + 标题 + 时长）。写路径用 `fs::proximate` 而**不是** `fs::relative`：后者要求目标文件存在，缺失曲目会直接报错。算出的路径里出现 `..`、或结果仍是绝对路径（跨盘）时退回绝对路径，避免写出一串 `../../..` 反而更难用；分隔符统一成 `/`。`M3uWriteStats` 回传「写了多少、其中多少相对 / 绝对」，界面据此提示「相对路径，可整包搬移」或「绝对路径，换机器需重新定位」。导出对话框默认落在曲库目录，默认就是相对路径。
> - `#EXTINF` 现在写真实的「艺术家 - 标题」与秒数（原来是 `-1` + 文件名），导出的列表在别的播放器里能直接看到曲目信息。
> - **重新定位**：`LibraryService::relocate(old, new, &error)` 校验新文件存在、扩展名在白名单内、未被其它记录占用，再用 `read_metadata` 重析，保留 `added_at` / `play_count` / `last_played_at`，重新生成封面，最后 `sort_and_index` + `save()`。`PlaybackStore::replace_path` 与 `PlayQueue::replace_path` 把歌单、历史、会话队列里的旧路径一起换掉（历史里新旧两条合并成一条：次数相加、时间取更近）。UI 在缺失曲目的右键菜单里加「重新定位…」，对话框默认定位到旧路径所在目录。
> - 踩坑：右键菜单项按行高估算很容易偏 15~20px（本次把「重新定位」点成了「复制文件路径」），改成逐行扫描亮像素量出真实中心（项间距 28px）才对上。
> - 验证：`--store-test` 增加相对路径导出（同树→相对、跨盘/需 `..`→绝对、EXTINF 标题与时长）与 `replace_path`（歌单 / 历史合并 / 会话队列、幂等）；`--library-test` 增加 relocate 断言（改路径后可读、`added_at` 不变、拒绝不存在 / 非音频 / 已占用）。便携模式实测：把 `夜航西飞.mp3` 移走并标 `missing`，右键「重新定位…」指到新文件后列表立即恢复正常、封面重新生成、可以播放，`library.json` 里路径已更新且 `missing` 归零。
> **M4 第六刀（2026-11-06 傍晚续）**：搜索结果按专辑分组。
> - 命中 ≥3 首、且能归出多组（或存在标题精确命中）时才分组：标题与搜索词完全一致的曲目置顶为「精确匹配（N 首）」，其余按「专辑 · 专辑名 · 艺术家」分段，组内按碟号 → 音轨号 → 标题排序；只归出一组或命中太少时保持平铺，避免标题行比曲目还多。
> - 实现拆成 `plan_song_groups()`（纯计算，返回 `SongGrouping{exact, groups, grouped}`）与 `fill_search_hits()`（铺行）。提示行的「按专辑分组」文案与列表排版共用同一份 plan，不会出现「提示说分组、列表却平铺」。
> - **`song_view` 只装曲目 id，分组标题行不入表**，所以播放队列与可见顺序天然对齐（`replace_queue_with_library` 里的 pos 可直接用）。
> - 标题行 `user = nullptr` → 双击/右键回调按 `raw == 0` 跳过；再挂 `on_song_select` 在点中后立刻 `vgui_list_select(list, item, 0)` 撤销选中（会重入一层 notify，回调判 `!selected` 立即返回），否则整行高亮成一条色带、还能被回车激活。
> - 顺手修：播放栏标题原来只取解码器标签（ID3v2 读不到时退化成文件名，显示成 `e02`），改为优先用曲库 `title`，与队列页 / 列表一致；封面查找合并进同一次 `find_by_path`。
> - 验证（便携模式截图）：搜 `night` 命中 8 首 → 「精确匹配（1 首）· Night」+「专辑 · Midnight Radio · Chen Mo（3 首）」+「专辑 · Night Flight · Lin Shen（3 首）」+「专辑 · Nights · Su Wan（1 首）」；点标题行不高亮、回车不播放；双击 Night Train 后队列 8 首且顺序与列表一致；搜 `daylight`（单组 3 首）与 `morning`（1 首）保持平铺、提示行不带分组文案。回归全绿。
> **M4 第七刀（2026-11-06 傍晚续）**：Opus 解码（`opusfile`）。
> - vcpkg 清单加 `opusfile`（传递 `opus` + `libogg`，二者源码本机 `downloads/` 已有缓存，离线可装）；CMake `find_package(OpusFile CONFIG REQUIRED)` + 链接 `OpusFile::opusfile`。头文件是 `include/opus/opusfile.h`（**不在 include 根**，且与 TagLib 自带的 `opusfile.h` 同名，别写错）。
> - `Decoder` 增加 `Kind::Opus`。不用 `op_open_file()`（只收 `const char*`，MSVC 按本地代码页打开，中文路径必挂），改用 `op_open_callbacks()` + 自定义 `OpusFileCallbacks` 包一层 `FILE*`（read / seek / tell / close，Windows 走 `_wfopen` / `_fseeki64` / `_ftelli64`）。
> - 读取用 `op_read_float_stereo()`：Opus 解码输出固定 48 kHz，且它直接给交错 float32 立体声，所以在 `read_stereo()` 开头单独 return，跳过其它格式那套「单声道复制 / 多声道取前两路」的转换。
> - 时长取 `op_pcm_total(of, -1)`，seek 用 `op_pcm_seek()`。`.ogg` / `.oga` 现在先按 Vorbis 试、失败再换 opusfile —— 不少源把 Opus 直接装进 `.ogg`；`.opus` 直接走 opusfile。
> - 关闭路径的坑：`op_free()` 会回调 `close()` 关流，但 **`op_open_callbacks()` 失败时不会回调**（头文件写明）。用 `OpusStream{ FILE*, bool closed }` 记状态，失败分支自己关，`closed` 标记保证不会二次 `fclose`。
> - 曲库扩展名白名单加 `.opus`（`supported_extensions()`），封面内嵌图白名单同步（`std::array` 大小 7 → 8，否则 C2078），两处文件对话框过滤器也补 `*.opus`。
> - 验证：ffmpeg 用原生 opus 编码器（`-c:a opus -strict -2`，本机构建没有 libopus）生成 3 秒样本；`--audio-test` 对 `.opus` 与「Opus 装在 `.ogg` 里」两份都通过（时长 3000 ms、播放前进、暂停不动、seek 到 2097 ms、结尾 2993/3000）；`--library-test out/opus-test`（3 首中文名 `.opus`，满足 relocate 需要多文件的前置条件）元数据 / 增量 / relocate 全绿；便携模式实测列表显示「Opus 测试音 · music · opus-test · 0:03」，双击后播放栏 0:02 播放中 → 0:03 播完。
> **M4 第八刀（2026-11-06 傍晚续）**：TagLib 静态链接的发布合规检查。
> - `dumpbin -dependents out/bin/x64d/music.exe` 实证：导入表只有系统 DLL（KERNEL32 / USER32 / GDI32 / WINMM / IMM32 / ole32 / OLEAUT32 / VERSION / ADVAPI32 / SETUPAPI / SHELL32），SDL3、TagLib、opusfile、opus、ogg、harfbuzz、fontconfig、freetype、ICU、vulkan-loader、glslang、libpng、zlib、expat、brotli、bzip2 全部静态链接进 exe。
> - **关键结论**：TagLib 是 `LGPL-2.1-only OR MPL-1.1` 双许可（`COPYING` 只有 LGPL 全文，`COPYING.MPL` 是 MPL-1.1，单独一个文件——只看 `copyright` 会漏掉 MPL 这条腿）。按 **MPL-1.1** 分支使用即可满足静态链接：MPL 是文件级 copyleft，不要求「让用户重新链接修改后的库」（那是 LGPL-2.1 §6 的义务）；本项目不修改 TagLib 源码，因此只需附 MPL 文本 + 注明源码出处。
> - **真正的坑是 FreeType**：`FTL OR GPL-2.0-or-later` 双许可，由 fontconfig / harfbuzz 传递引入且确实静态进 exe。若被认定为 GPL 分支，整个 exe 都要 GPL 化。必须明确按 FTL 使用，并在文档中写 FTL 的致谢原文。
> - 许可数据来源：vcpkg 的 `vcpkg.spdx.json` 里 `licenseDeclared` 全是 `NOASSERTION`（不可用），改从各 port 的 `vcpkg.json` 的 `license` 字段读；`vulkan-loader` / `glslang` / `pkgconf` 的 port 未填该字段，按上游公开许可登记并标为待复核。
> - 落地：新增 `docs/third-party-licenses.md`（结论、依赖许可表、两条路径对比、FreeType 义务、发布检查清单、已知缺口）与 `tools/collect-licenses.sh`（从 `share/*/copyright` 收集 30 份许可证全文 + 补 TagLib 的 `COPYING.MPL`，输出到 `dist/LICENSES/` 与清单 `dist/LICENSES-MANIFEST.txt`；`dist/` 已加入 `.gitignore`，属发布产物），README 的依赖说明改为指向该文档。
> 仍待做：（无）格式、曲库、播放数据、合规四条线均已闭环；后续原计划项只剩把 `LICENSE.txt` 的 `[year] [fullname]` 占位符补成真实信息，以及大曲库（10 万首）压测 —— 已在 M4 第九刀完成。

> **M4 第十刀（2026-11-06 晚）**：均衡器 / DSP 链路。
> - **挂载点**：解码线程 `read_stereo()` 之后、`SDL_PutAudioStreamData()` 之前（不在音频回调里）。设置变化只影响其后解码的数据（缓冲里最多 1.5 秒旧设置）；增益变化重算系数但**保留滤波状态**（无咔嗒声），换曲/seek 时 `reset()` 丢余响。
> - **实现**：`src/audio/Dsp.{h,cpp}` —— 10 段 peaking 双二阶（RBJ Cookbook，Q=1.1，31 Hz..16 kHz），转置直接形式 II，每段左右声道独立状态；零增益段系数置直通并在 process 里整段跳过（常见只动两三段的情形接近零开销）；输出限幅 [-1,1]。
> - **线程模型**：`AudioEngine::set_equalizer()` 把设置拷进 `eq_next` + `eq_dirty`（mutex 保护），worker 在解码循环里检测脏标记后 `configure()`。
> - **持久化**：`playback.json` 顶层 `eq`（enabled/preamp/gains[10]，读入时钳制 ±12）。`store.set_eq()` 只写内存 —— 滑杆拖动每帧回调，立即写盘会产生大量小 IO；由帧循环 5 秒节流写与退出强制写带走。
> - **UI**：设置页「均衡器」卡片：启用开关（关闭=直通）、8 个预设（低音增强等带提升的预设自动配负前级）、前级滑杆、十段滑杆行（频点标签 + 滑杆 + 实时增益文本）。滑杆回调经 widget 指针反查频段；预设按钮载荷 `eq_preset_targets` 随重建回收。
> - **设置页滚动**：加入 EQ 后设置页远超一屏 —— 内容套 `vgui_panel_set_scrollable(page,0,1)`；点预设/开关会整页重建，重建前 `vgui_panel_get_scroll` 存进 Shell、建完 `set_scroll` 恢复。**坑**：内层面板指针随内容区销毁，重建开头若对悬垂指针 `get_scroll` 直接崩溃（实测）—— `vgui_widget_clear` 后必须置空。
> - **WRAP 布局坑**：预设按钮行用 WRAP 会按初始宽度预留换行高度，留出一大块空白；八个短按钮定宽 78px 用 ROW + 固定行高即可。
> - **测试**：新增 `--dsp-test`（纯数学、无音频设备）：关闭逐位直通、1 kHz 中心 +6 dB 实测 6.00 dB、62 Hz 段拉满对 8 kHz 信号 +0.00 dB（隔离）、前级 -6 dB 精确、reset 确定性、大增益限幅；`--store-test` 加 eq 往返断言。UI 实测：预设点击 → 滑杆/标签/开关/JSON 全联动，重启后设置恢复，滚动位置保持。
> 仍待做：睡眠定时、歌词、gapless。
>
> **EQ 弹出对话框（v0.2.1，2026-12-14）**：配置从设置页移入独立 modal 对话框（`build_eq_dialog()` 用 `vgui_widget_create(ctx, VGUI_PANEL, nullptr)` 建游离面板，只建一次，`vgui_modal_show` 显示、`destroy_on_close=0`）。前级 + 10 频段改为竖排（`vgui_widget_set_vertical(slider,1)`，26×180），每列底端一个 `VGUI_EDIT` 数值框（`on_eq_edit_text` 用 `strtod` 宽松解析、夹到 ±12 dB；编辑时不回写自身文本以免打断光标）。滑杆与数值框双向同步，预设/启用开关就地刷新两处。入口：播放器栏桌面歌词图标旁的「均」按钮（`on_eq_launcher_click`）与设置页「打开均衡器…」。窄窗口下播放栏 EQ 按钮隐藏（`width < 900`，`layout_player_bar`），避免挤压进度条——`test_player_bar_layout` 在 760px 曾因此失败（seek 仅 50px、shuffle 不可点），修复后全宽度通过。对话框预设/编辑框的回调载荷用独立 vector 持有，不与设置页重建共享生命周期。`MUSIC_EQ_DIALOG_TEST=1` + `--smoke-test` 覆盖构建/渲染/modal 生命周期。

> **EQ 即时生效修复（2026-12-14）**：用户反馈"切换预设/改参数要等约 1 秒才听见"。根因是 EQ 在喂入 SDL 流之前处理，流里已积压 `kBufferSeconds=1.5` 秒用旧系数处理的 PCM，只重算系数（`eq_dirty`）要等这段排空。修复：`set_equalizer()` 额外置 `eq_flush_requested`，worker 循环开头调 `Impl::apply_eq_flush()` —— 按 `fed_frames - queued_frames()` 算出用户此刻听到的帧，清流、`decoder.seek()` 回该帧、`fed_frames=0` / `seek_base_ms` 重设为该帧时间，`eq.configure()+reset()`、`spectrum.reset()`，用新系数即时重填；seek 失败则只改系数、不动时间轴（位置不跳）。淡化中（`fading` 或 `active != stream`）跳过 flush，等淡化结束系数自然生效，避免打乱双流时间轴。`--audio-test` 增加断言：播放中切 EQ 后状态仍为 Playing、位置漂移在 -120~+350 ms（实测 +107~+128 ms，仅正常播放推进，无 1.5 秒跳变）。
> - **UI 局部刷新**：预设/启用开关原先置 `pending_content_rebuild` 整页重建（设置页控件多，明显卡顿）；改为 `refresh_eq_widgets()` 就地 `vgui_widget_set_value` 十段+前级滑杆、`set_text` 增益标签与提示行。`vgui_widget_set_value` 内部 `notify=false`（已核对 `vgui_set_value_internal`），不会反向触发滑杆回调。Shell 新增 `eq_status_label`，内容区重建时把这批控件指针一并置空，避免悬垂。

> **M4 第十一刀（2026-11-06 晚）**：交叉淡化（crossfade）。
> - **双流混音**：设备用 `SDL_OpenAudioDevice` + `SDL_CreateAudioStream` 显式打开（**不能用 `SDL_OpenAudioDeviceStream`——它打开的设备禁止再绑第二条流**，实测报 "Cannot change stream bindings"）。淡化开始时为下一首建第二条流绑到同一设备，SDL 自动做两路混音与重采样——**两首采样率不同（44.1k→48k）也能淡**。淡入流转正后成为喂料流，旧流解绑销毁；设备流只在 shutdown 时 `SDL_CloseAudioDevice`。
> - **喂料流抽象**：`active` 指针指向当前曲目写入的流（平时=主流，转正后=原淡入流）；`queued_frames()`/喂料都走 `active`。EQ 两路各自一份（`eq`/`eq_fade`），转正时 `std::move` 接管滤波状态，互不污染。
> - **触发按「可听位置」**：喂料比播放最多超前 1.5 秒缓冲，短曲会早早解码到头（`eof`）但缓冲里还有没放完的声音——触发条件不能要求 `!eof`，且必须放在自然结束检测**之前**（否则被 Ended 分支抢走，实测踩坑）。触发窗口 `duration - position <= fade 秒` 且仍有可听剩余。
> - **斜坡按可听时间推进**：流增益在设备取数时才生效（已入缓冲的帧不携带增益），进度用 `fed-queued` 而不是已喂帧数，否则斜坡超前 1.5 秒。淡化期间小块喂数（1024 帧 ≈21ms）让台阶更细。
> - **转正后清空 `next_path`**：否则转正后立刻又满足触发窗口，把刚转正的这首再淡入一遍（实测踩坑）。UI 检测到 `advance_seq` 变化后把队列对齐并推来新的下一首。
> - **取消路径**：切歌/停止/seek/重播一律 `cancel_fade()`（销毁淡入流 + 关下一首解码器 + 复位增益）；淡化启动的解锁窗口内来任何命令都放弃本次淡化（`still_valid` 校验，注意 eof 是预期状态不算失效）。
> - **队列对齐**：`PlayQueue` 新增 `peek_next(shuffle,repeat_all)`（顺序=确定性的下一首；随机=缓存一次抽选，重复询问不换目标，队列/当前曲目一变即失效）与 `adopt_peeked()` / `adopt_path(path,shuffle)`（引擎已播预取曲时对齐：不走 `set_current`——那会重置随机状态丢掉本轮已播标记）。UI `adopt_engine_advance`：记录播放历史（单曲循环原地重播除外）、`persist_now`。`push_next_to_engine` 放在 refresh_player **最后**——Ended 处理与转正对齐都可能刚改过队列。
> - **持久化**：`playback.json` 顶层 `crossfade {enabled, seconds}`（读入钳制 0.5–12）。
> - **UI**：设置页「播放」卡片：交叉淡化开关（切时提示行变文案+立即落盘）、时长滑杆 0.5–12 秒（0.5 步进，拖动走 5 秒节流）。单曲循环=淡出自己淡入自己（无缝循环）；随机模式预取的下一首参与淡化。
> - **测试**：新增 `--crossfade-test`（内嵌 WAV 生成器）：440Hz@44.1k + 880Hz@48k 各 3 秒、1.5 秒淡化——断言转正时仍 Playing（无缝）、标题/时长/advance_path 已换、不经 Ended、第二首自然播完。UI 便携模式实测（30s+120s、8 秒淡化连拍）：alpha 到 0:30/0:30 时仍是「播放中」（自然结束必现「播放结束」），转正后 beta 显示 0:11（重叠已消耗 8s）——无缝链路实证。`--store-test` 加 crossfade 往返+钳制断言。回归全绿（crossfade/store/dsp/五格式 audio/smoke）。

> **M4 第十二刀（2026-11-07 上午）**：歌词显示 / 全屏歌词页（参考酷我音乐）。
> - **LRC 模块**：新增 `src/library/Lyrics.{h,cpp}`（无第三方依赖）。**整篇先解码再解析**——GBK 双字节第二字节可能落在 `[`、`:`、`]` 上，按原始字节找标签会切碎中文。编码探测：UTF-8 BOM / UTF-16LE、BE BOM（自写代理对合并）/ 合法 UTF-8 / 否则 Windows `MultiByteToWideChar(936)` → UTF-8。
> - **语法覆盖**：`[ti:/ar:/al:/by:/offset:]` 元数据、`[mm:ss]` / `[mm:ss.xx]` / `[mm:ss:xx]` / `[mm:ss.xxx]`、一行多个时间标签（合唱/复用，也支持同时间戳翻译双行）、`<mm:ss.xx>` 逐字增强标签降级为整行、`[offset:+500]` 整体提前、空文本行（间奏）保留、`stable_sort` 处理乱序与重复。`line_at(ms)` 二分查最后一行 `time<=ms`，首行之前返回 npos（前奏不高亮成蓝色）。
> - **文件查找**：音频同目录同名 `.lrc` / `.LRC` / `.Lrc`，另找 `Lyrics/`、`lyrics/` 子目录；全程 `path_from_utf8` / `path_to_utf8`（中文路径）；只按曲目路径缓存一份，切歌才重读盘。
> - **页面骨架**：新增 `Page::Lyrics`（不进侧栏导航），`build_layout` 分流到 `build_lyrics_layout`——root = [header 64px, 主体, 播放栏]，**隐藏顶栏/侧栏但保留播放栏**（`refresh_player` 的所有控件引用因此仍有效）。`shell.content` 保持 nullptr，`pending_content_rebuild` 自然跳过，不会误清歌词行。进入/离开走 `pending_ui_rebuild` 整树重建（事件回调里销毁自己是崩溃源）。
> - **左上角返回箭头**：新增 `IconKind::Back`（SDF 画的 ← 字形）+「返回主界面」标签；`Esc` 与 `L` 也可返回。入口三处：顶栏「歌词」按钮、播放栏封面点击（子 IMAGE 必须 `set_input_enabled(0)` 否则 PANEL 收不到 CLICK）、单键 `L`（`Ctrl+L` 仍是定位当前曲目）。返回目标是**进入前的页面**，不是写死首页。
> - **滚动与高亮**：歌词行固定 46px，滚动面板上下各垫 `view_h/2 - row_h/2`，于是 `scroll_y = 当前行索引 × 46` 恒把当前行送到中线；每帧按 0.20 系数平滑插值并用 `content_h - view_h` 钳制。当前行 21px 蓝色、邻行 18/16px 逐级降 `opacity`，只在索引变化时整列重刷（约 2~4 秒一次，非逐帧开销）。`vgui_panel_set_scroll_listener` 区分用户滚动与程序化滚动（标志位屏蔽），手动滚动暂停跟随 3 秒。
> - **交互**：点任意歌词行 `seek` 到该句；无歌词显示「暂无歌词 / 纯音乐，请欣赏」+ 放置说明；切歌（含交叉淡化转正）用 `snapshot.advance_path` 而非 UI 队列作 key，歌词跟得上引擎实际在播的文件。左侧大封面无封面时把 52px 占位音符缩到 100px `FIT_CONTAIN`（直接拉到 260px 会糊且偏心），有封面才 260px `FIT_COVER`。
> - **坑**：滚动面板只设 background 透明仍会画默认边框（要 `make_flat`）；`vgui_widget_clear` 必须先于释放行回调载荷 `lyrics_targets`，否则 clear 过程里可能摸到悬垂指针；标题不用 LRC `[ti:]` 兜底会在起播瞬间从「夜航」跳成文件名。
> - **测试**：新增 `--lyrics-test`（多时间标签 / offset / 乱序 / 逐字标签 / 三种编码 / 中文路径同目录查找 / `line_at` 边界），自测媒体自动删除以免污染 `--library-test out`。UI 便携实测：歌词页渲染、返回箭头 / `Esc` / `L` 三种返回、起播 0:10 蓝色高亮自动滚动、点歌词行 0:03→0:12、切歌换到 `lyric-b.lrc`、删掉 `.lrc` 后显示「暂无歌词」且无旧歌词残留、返回主界面后播放不中断。回归全绿（lyrics/store/dsp/crossfade/library/五格式 audio/smoke），Debug + Release 双配置 0 错误 0 警告。
> **M4 第十三刀（2026-11-07 上午）**：歌词页实时频谱可视化（真实 FFT）。
> - **分析模块**：新增 `src/audio/Spectrum.{h,cpp}`（无第三方依赖）。单声道 PCM → 2048 点周期 Hann 窗 → 原地 Radix-2 FFT（预计算窗与 bit-reversal 表、twiddle 递推）→ 64 个对数频段（30 Hz–min(18 kHz, Nyquist)）→ 频段内 RMS 幅度转 dB（-80..0 dB → 0..1）。Hann 相干增益是 N/4，归一化常数用 `4/N`。
> - **时间轴对齐（关键）**：引擎喂料比听感超前约 1.5 秒（SDL 流缓冲）。`SpectrumAnalyzer::push` 用 worker 独占的 pending 单声道缓冲凑窗，按 hop=1024 产出带「曲目内时间」标签的帧写入 160 槽环形历史（mutex 保护）；`sample(audible_ms)` 从最新往回找 `time_ms <= 可听位置` 的帧。若直接显示最新喂到的帧，柱子会提前约 1.5 秒抢拍。同一时间戳的帧取逐频段 max（为两路淡化预留）。
> - **引擎接线**：EQ 之后、入 SDL 流之前 `push(stereo, got, seek_base_ms + fed_frames/rate, rate)`，正常解码循环与 `fade_step` 各一处；淡化只分析旧曲（淡入流时间轴不共线）。`clear_track / apply_seek / play / restart / promote_fade` 五处 `spectrum.reset()`，避免换曲或 seek 后旧帧被误取。`AudioEngine::read_spectrum()` 在非 Playing 状态直接输出 0，UI 侧自然衰减。
> - **绘制**：`VGUI_CUSTOM` 矢量回调——`vgui/backend/vgui_sdl3.h` 已带出 `ovg_ctx_cb*` / `rvg_t*`，无需新依赖或每帧纹理上传。每帧 `cb->new_path` + `rounded_rectangle` + `set_source_rgba(0..1)` + `fill`；64 根柱，蓝(`kAccent`)→青→紫渐变、柱顶高光（v>0.18 才画，否则矮柱连成白线）、峰值保持帽（仅 `peak-display>0.06` 才画）、底部淡倒影与基线；UI 侧 `1-exp(-dt*26/9)` 做上升快下降慢的平滑 + gamma 0.78；无声时是一排淡色待机点。`spectrum_widget` 在 `reset_ui_refs` 里置空。
> - **坑**：`music.cpp` 的 `windows.h` 会定义 `max` 宏顶掉 `std::max`（C2589），必须在任何间接包含 windows.h 的头之前 `#define NOMINMAX`；`vgui_custom` 的 `new_path` 实为 `clear_path`，每根柱前调用才不会把路径串起来；`set_source_rgba` 收 0..1 float，内部打包成 `0xAABBGGRR`，别自己按 RGBA 字节序拼。
> - **测试**：新增 `--spectrum-test`：100 Hz / 440 Hz / 4 kHz 峰值 band 13/27/49 有序、440 Hz 能量隔离、静音全 0、白噪声 64/64 全亮、含 NaN/±3.0 输入仍钳在 0..1、按可听时间取帧与 reset。UI 便携实测（4 组和弦交替的 WAV）：0:06 是中频几个峰、0:11 是低频整片高柱，形状截然不同；暂停 3.7 秒后频谱归零；切到第二首继续跟随；返回主界面无残留、重进歌词页（整树重建）频谱仍工作。全量回归（spectrum/lyrics/store/dsp/crossfade/library/五格式 audio/smoke）全绿，Debug + Release 双配置 0 错误 0 警告。
> 仍待做：睡眠定时、gapless、桌面歌词、封面环形频谱。
>
> **复核注记（2026-12-20）**：上文各处「仍待做」中的睡眠定时、gapless、桌面歌词均已落地（见 README 与 M5/M6 实现）；封面环形频谱已于 2026-12-20 落地（歌词页封面外圈放射条，读底部频谱条已平滑的频段值）。保留原文仅作里程碑记录，当前待办以第 3 节表格标注为准。

> **M4 第九刀（2026-11-06 晚）**：大曲库（10 万首）压测与优化。
> - **基线**：Debug `/Od` 加载 10 万首 JSON（约 40 MB）要 38 秒 —— 打点定位：解析 14.7s、字段 5.7s、排序 5.2s。Release 实际只要 1.5 秒，大头是 Debug 优化缺失 + MTd 调试堆。
> - **构建侧**：新增 `x64-release` preset 与 `BUILD=x64-release bash out/build.sh`（SDK 的 `bin` 目录必须进 PATH，否则 CMake 探测 rc.exe 失败；winrt 头在 SDK 的 `cppwinrt/` 子目录，INCLUDE 要单独加）。`LibraryService.cpp` 单独开 `/O2`（`set_source_files_properties` + 从 Debug flags 去掉 `/RTC1`，二者互斥 D8016）—— 曲库加载是纯数据搬运，Debug 下也该秒开。
> - **解析侧**：`read_json_file` 整块读入再 `json::parse(c_str() 版本)`——`operator>>` 逐字符穿流缓冲区慢一个量级；迭代器版本在 Debug 有调试检查反而更慢，必须用 `c_str()`。
> - **聚合缓存**：`albums()` / `artists()` 原来每次调用全表扫 10 万首并排序，加 `aggregates_` 缓存 + `invalidate_aggregates()`（load / 增量扫描 / relocate 三处失效）。
> - **UI**：vgui 列表本就是虚拟列表（只实例化可见行），10 万行建列表 116ms、滚动 60fps（帧打点 `[profile] N frames, max X ms`）。专辑页 2000 张卡要 739ms → **分批**：首批 120 张 + 提示行同排的「显示更多」按钮（放网格之后会被 grow=1 的网格盖住点不到，必须同行）；专辑详情页落地（标题/年份/时长/曲目列表 + 返回），卡片子控件 `set_input_enabled(0)` 让点击落在 PANEL 上；专辑/首页卡的 `CardTarget` 载荷统一 `shell.album_card_targets`（`unique_ptr`）随重建回收。
> - **队列上限 `kMaxAutoQueue=2000`**：大列表双击不再整库入队，改为取「同一张专辑的连续段」（歌曲页按专辑排序，相邻同专辑即整碟）；超出上限只放点击那首。实测双击 Album 0000 首曲 → 队列恰好 50 首、自动连播到「播放结束」。
> - **uitool 加 `dclick`**：跨进程的两次 `click` 各有 150ms 前台切换 + Sleep，SDL 的多击判定会失效（双击永远不触发）——同进程连发两对 down/up 解决。
> - 实测（Release、便携模式）：启动加载 ~1.3s（parse 1037ms / fields 217ms / sort 51ms）；歌曲页 116ms、专辑页 15ms、详情 4ms、艺术家 4ms、搜索「album 1999」50 命中 27ms；`MUSIC_LIB_PROFILE=1` 输出各阶段打点。回归全绿（store / tag-samples / opus / 全量曲库 / 五格式音频 / 双配置 smoke）。

> **M4 第十四刀（2026-12-14）**：封面解码图像内存 LRU（P0 收尾）。
> - `CoverCache::load()` 原先每次都读磁盘 PNG 并走 stb_image 解码；纹理被回收后翻回旧专辑就要重解一遍。现在进程内维护 `list + unordered_map` 的 LRU（表头最近使用，O(1) 命中/淘汰），上限 64 张 256×256 RGBA ≈ 16 MiB，与 GPU 纹理软上限对齐；磁盘缓存仍是权威副本，随时可丢弃重建。
> - `set_root()` 换库时整表清空，`ensure()` 重建 PNG 与 `invalidate(key)` 都按 key 丢弃旧解码结果；`load()` 读盘期间加互斥，二次查表避免并发重复插入。命中/未命中/累计淘汰计数开放给设置页与断言。
> - 设置页「曲库」卡片在原「封面纹理缓存」下补一行「封面内存缓存 N 张 · 上限 64 张 · 已回收 K 张」；`--library-test` 生成 72 张 256px PNG，断言常驻 64 / 淘汰 8、重复读取命中不读盘、最早那批淘汰后仍可从磁盘重载且像素正确、覆盖写盘后 `invalidate` 能读到新图。Debug/Release 均通过，UI `--smoke-test` 渲染 120 帧无异常。
> - **v0.2.2 收尾**：进度条解码色带改用滑块相同的 `value → 滑钮中心` 映射，从 0 开始的区间补齐左侧 `knob_radius`，与播放填充长度一致；均衡器 dB 数值框只接受十进制数字/单小数点/前导负号并夹取到 ±12 dB，`MUSIC_EQ_DIALOG_TEST=1` 增加过滤与夹取断言；`--library-test` 的临时目录改走 `weakly_canonical`，消除 Windows 盘符大小写导致的 `find_by_path` 误判。双配置 10 项核心自测 + 三种冒烟模式 + 多格式曲库测试全绿。

> **M4 第十五刀（2026-12-14）**：中英双语界面（i18n）+ vgui 子模块更新。
> - 子模块 `third_party/vgui` 更新到 `dff8988`（`vgui_text_prepare` 用 `word_wrap=2`，保住阿拉伯语连写整形）。
> - 新增 `src/i18n/I18n.{h,cpp}`：复用 vgui 字符串表，中文原文作 key、`en` 表存约 450 条英文译文，`set_language("")` 显示中文原串 / `"en"` 查表且未命中回退 key；`tg()`/`tgf()` 供全局与模板化翻译。语言偏好落 `playback.json` 的 `language`。
> - UI helper 统一翻译静态文案；动态拼接文案在 94 处拼接点逐段用 `TZ()` 包裹，中文标点（「」（））在英文下换半角；设置页「外观 → 界面语言」两按钮即时切换，沿用主题切换的整树 rebuild 保留队列/播放/滚动状态。桌面歌词浮层文本与窗口标题同步本地化。
> - **踩坑**：`set_text()` 的缓存若改成存译文，切页后控件已销毁时缓存比较失配会访问悬垂 widget，Debug UI 压力测试稳定崩溃；改回缓存存原文并与原文比较（文本不变就不碰控件）后修复。另一次 Release 偶发段错误源于 PlaybackStore 新增字段后增量构建的陈旧 obj（ABI 不一致），干净重建后消失。
> - `MUSIC_I18N_TEST=1` + `--smoke-test` 断言词条表加载、中英切换、模板翻译、回退与持久化；双配置 10 项核心自测 + 四种冒烟（含 i18n 与 UI 压力）全绿。
> - **v0.3.0 收尾**：语言名「中文」不进译文表，英文界面下仍保留原生写法；i18n 冒烟新增 `name=ok` 断言。版本号升至 0.3.0，随 i18n 功能一并发布。

> **M4 第十六刀（2026-12-15）**：MIDI 状态快照 seek + 两处 UI 裁剪修正（commit `9601891`）。
> - **状态快照 seek**：`AlgoMidiRenderer` 每 5 秒在渲染块末保存快照（`frame` / `event` / `released` / `channels[16]` / `voices[64]`，含相位与噪声种子），上限 512 个。`seek(target)` 取 `frame ≤ target` 的最近快照恢复，只补不到一个间隔的帧；未命中才从头。关键：seek 走 `reset_state()` 而非 `reset()`，避免回退一次就清掉后续区间已建立的快照；`update_tuning()` 作废全部快照。诊断 `snapshot_count()` / `last_seek_replayed_frames()`。实测 `onestop.mid`（247.9s / 12463 事件）中点 seek 从线性 19.6s 降到 0.49s，逐样本一致。新增 `--midi-seek-bench <路径>`。
> - **进度条色带**：端点改按控件整条宽度 `x + fraction * w` 映射，与灰色滑轨等长；此前用滑钮中心范围两端各短一个 `knob_radius`。
> - **描边按钮裁剪**：按钮行高统一 44px 并居中，给 34px 描边按钮的 1px 边框留裁剪余量；覆盖全站按钮行与桌面歌词配色色块行。
> - Debug/Release 重建、12 项核心自测、库测试、四组冒烟全绿。

> **M4 第十七刀（2026-12-15）**：修复"发布后跳转仍要十几秒"——快速状态重建。
> - **根因**：发布 zip 里是旧 exe（无快照修复）；更关键的是快照只在渲染经过时生成，冷启动跳到中段目标处还没有快照，seek 仍逐帧合成整段前半曲音频再丢弃（实测 24.2 秒）。此前的 bench 是先渲染到中点再 seek，测出 0.49s，掩盖了真实场景。
> - **修复**：`AlgoMidiRenderer::fast_advance(target)` 在 seek 时只 `dispatch` 事件 + 闭式重建声部状态（相位按 `elapsed` 解析、低通取稳态、鼓用扫频积分），不再合成被丢弃的音频；复杂度与跳转距离无关。快照保留用于把需调度事件压到一个间隔内。
> - **取舍与验证**：相位起点与顺序播放不同，不再逐样本一致；改用 `AudioSignature`（RMS + 过零密度）断言听感一致。`onestop.mid` 冷启动跳中点：24.2 秒 → 1.4 ms（Release），`sig=ok`。全量自测与四组冒烟通过。
> - 版本号升至 0.3.1，随修复一并发布。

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
- 扫描线程池（2–4 线程）、封面纹理 LRU 淘汰（64 张上限）。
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
- 安装包与卸载注册。（已落地：NSIS 每机安装包 + 卸载，安装时写 HKCU 文件关联）

**验收**：系统媒体面板显示正确信息并可控制；双击关联文件能播放；二次启动不新开实例。

### M7：性能、测试与发布（5–7 天）

- 10 万首合成曲库压测：扫描、列表、搜索、内存。
- 长时间播放测试、崩溃转储、日志。
- 打包（CPack ZIP/NSIS）、图标、版本信息、许可文件。（已落地：ZIP 便携包与 NSIS 安装包双出，实测静默安装/卸载）
- 用户文档与快捷键说明。

**验收**：达到第 1.3 节全部指标；安装/卸载干净；首次启动引导添加音乐目录。

**总工期估算**：约 38–56 个工作日（8–11 周）。  
若需缩短，可先砍 P2，并把 P1 的交叉淡化、标签编辑、桌面歌词后置；M0–M4 是不可压缩的主干。

---

## 8. 测试与质量

### 8.1 单元测试

- 队列：插入、删除、重排、随机、上一首/下一首、循环边界；随机一轮不重复与历史回退（`--store-test` 已覆盖）。
- 歌单：增删、重命名、去重、收藏、中文名称与路径往返、历史上限、会话恢复、`.bak` 回退、队列内移动、M3U8 读写与相对路径解析/导出、换路径后歌单与历史与队列的批量改写（`--store-test` 已覆盖）。
- 播放模式：顺序 / 列表循环 / 单曲循环 / 随机（不放回）。
- 结尾判定：等设备尾部缓冲放完才进 Ended，并有停滞兜底；`--audio-test` 会断言位置到达 `duration - 60ms` 内。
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

> **状态（2026-12-20）**：以上手工验收项经用户确认通过。此确认只覆盖本节清单，不替代 §8.1/§8.2 的自动化自测记录；`library-backup-rotation.md` 所列长路径/多进程/断电等未测项仍按该文「不承诺」口径保留。

### 8.4 性能预算

| 项目 | 预算 |
| --- | --- |
| UI 帧时间 | < 16.6 ms（复杂页面 < 25 ms） |
| 音频回调 | < 2 ms（48 kHz / 256 帧） |
| 封面纹理内存 | GPU LRU 上限 64 张（256×256 RGBA ≈ 16 MB），播放栏封面常驻 |
| 封面解码内存 | CPU LRU 上限 64 张 RGBA（≈ 16 MB），磁盘 PNG 为权威副本 |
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
| TagLib 双许可（当前静态） | 分发合规 | 按 MPL-1.1 分支使用（见 `third-party-licenses.md` §3）：附 MPL 全文、注明版本与源码出处、不修改 TagLib 源码；无需改动态链接 |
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

> **状态（2026-12-20 复核）**：下列各项均已完成，本节保留为立项时的执行顺序记录，不再作为当前待办清单。当前未完成项见第 3 节表格标注、§8.3 后注记与 `third-party-licenses.md` 发布检查清单。

1. **定构建（已完成）**：vcpkg manifest 已接入 SDL3 与 vgui 依赖，vgui + ovg 子模块已添加；下一步建立 `music_core` / `music_tests` 目标。
2. **打通最小闭环**：SDL3 窗口 → 事件循环 → 打开 WAV/MP3 → 播放/暂停/seek/音量 → 底部播放栏。
3. **搭 vgui 骨架**：封装 `app_mgr` / `vgui_context`，接入主题与字体回退；先用内置 Button/Slider/List 做“歌曲列表 + 播放栏”一屏。
4. **定数据契约**：`Track`/`QueueItem`/`PlayerSnapshot` 结构体与事件枚举，保证 UI 与播放/曲库解耦。
5. **建测试基线**：doctest 接入，先覆盖队列、时间格式化、LRC、M3U。
6. **定视觉稿**：主窗口、全屏播放页、设置页三张高保真稿，再扩展自定义控件。

> 建议先做“垂直切片”而不是先写通用框架：一条真实歌曲从磁盘 → 解码 → 出声 → UI 进度 → 暂停 → seek 全链路跑通，再横向扩展曲库与控件。

---

## 12. 已知取舍与暂不做（2026-12-20 定版）

> 本节记录已经拍板「不做 / 换一种做」的事项、理由与重新评估的触发条件，避免日后把已决项当遗留待办重开。第 3 节表格中标注「已落地（…）」的取舍实现细节以各行注记与 README 为准，本节只记决定本身。

| 事项 | 当前决定 | 理由 | 重新评估的触发条件 |
| --- | --- | --- | --- |
| 自绘标题栏 | 不做，用原生标题栏 | Win11 Snap 布局与原生边框行为强绑定，自绘要完整处理 `WM_NCHITTEST`/DWM 命中与缩放，成本高、收益只是视觉统一（§9 风险表同条） | 决定做全窗沉浸式自定义外观，或上游 vgui 提供可靠的内边框命中支持 |
| 全局快捷键自定义组合 | 已落地（2026-12-20）：设置页五动作可录制新组合（至少一个修饰键，Esc 取消），持久化到 `playback.json` 并立即重新注册；缺省仍是 `Ctrl+Alt+Space/←/→/↑/↓` | 原先不做录制是因冲突排查成本；现以「保留修饰键要求 + 注册失败仅该项留空缺并记日志」控制风险 | 录制组合与系统保留键冲突时靠日志定位，不再扩自定义范围 |
| 不变调播放速度 | 变速变调（SDL `FrequencyRatio` 七档 0.5–2.0×） | 不变调拉伸（WSOLA/相位声码器）需单独算法与音质调参；学习/播客场景可接受音调变化，且位置按输入帧计数天然正确 | 出现明确的不变调需求（如语速训练）时单独立项评估算法引入 |
| 系统高对比（forced-colors） | 不适配，用「高对比」主题代替 | 主题系统已能做到黑底白字黄强调；强制色模式要逐控件双路径适配，成本与实际受益人群不匹配 | 屏幕阅读器/系统高对比用户提出具体可见性问题时再评估 |
| 裸 ADTS `.aac` / AIFF | 明确不收录 | MF 的 ADTS 媒体源实测约 3 帧后提前 EOS、AIFF 无内置 MF 媒体源；残缺支持比不支持更糟（§3.1 已注） | 找到稳定的系统解码路径，或决定引入 FFmpeg 作为可选后端（§9）时重开 |
| MIDI 采样音色库 | 暂时不做，算法合成是唯一后端（2026-12-20 用户确认维持此决定） | 2026-12-14 A/B 试听后确认算法音色可接受；采样路径的权利链与发行风险随移除一并关闭，见 §5.3.1 与 `decisions/midi-default-bank.md` | 出现明确的采样音质需求且权利链可闭合时重开 |
| 播放栏高度 | 实现 88px（2026-12-20 按设计稿回退） | 与设计稿一致；92px 的富余主要来自早期布局，88px 下封面+两行文本+按钮仍完整（布局冒烟覆盖） | 窄窗口出现挤压时再评估回 92px |
| 迷你播放器窗口位置 | 已持久化（2026-12-20）：位置随播放现场保存（`mini_x/mini_y`），创建后恢复，点不在任何显示器上时回退默认位置 | 与主窗口/桌面歌词的位置记忆同模式，成本低 | — |
