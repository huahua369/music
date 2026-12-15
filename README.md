# music

Windows 本地音乐播放器（开发中）。技术栈：C++23、SDL3、vgui（自研 GUI 库）。

当前版本：**v0.3.1**（快速状态重建，消除 MIDI 跳转等待），[Release 说明](https://github.com/huahua369/music/releases/tag/v0.3.1)。

当前已完成窗口宿主、音频内核、M2 主界面与 M3 曲库（扫描 + JSON 持久化 + 真实标签 + 封面缓存）：七页导航（首页 / 歌曲 / 专辑 / 艺术家 / 歌单 / 队列 / 设置）、三段式播放栏、曲目右键菜单、七套配色主题（暗色 / 亮色 / 深空蓝 / 森林绿 / 暗紫 / 曜石黑 / 淡粉红，设置页选择或 Ctrl+T 循环，随 playback.json 持久化）、**中英双语界面**（设置页「界面语言」即时切换，随 playback.json 持久化）、键盘快捷键，可打开本地 WAV / MP3 / FLAC / OGG Vorbis / Opus / M4A 文件并播放、拖动进度、调节音量。M3 顶栏「扫描曲库」选择文件夹后，后台线程递归扫描，用 **TagLib** 读取真实标签（标题 / 艺术家 / 专辑 / 专辑艺术家 / 流派 / 年份 / 音轨号 / 碟号 / 时长 / 比特率），文件名启发式只补标签缺失的字段；歌曲/首页/专辑/艺术家页展示真实曲目，双击或右键菜单可播放。扫描结果按 `path + size + mtime` 增量更新并**持久化到 JSON 文件**，重启自动恢复。

**封面**：TagLib 的 `complexProperties("PICTURE")` 统一提取内嵌图片（ID3v2 APIC / FLAC Picture / Vorbis METADATA_BLOCK_PICTURE / MP4 covr），无内嵌时回退同目录 `cover.jpg` / `folder.jpg` 等；解码后居中裁成正方形、缩放到 256×256 PNG 写入磁盘缓存。首页与专辑页的专辑卡、底部播放栏都显示真实封面，无封面时回退到标题哈希底色 + ♪ 占位。

**M4 播放数据**：歌单（新建 / 重命名 / 删除 / 增删曲目 / 清空 / 收藏）、播放历史（最近播放、播放次数）、播放现场恢复（队列、进度、音量、随机与循环模式）全部落在独立的 `playback.json`。首页「最近播放」显示真实历史，队列页显示真实标签与「下一首」预览，右键菜单可把曲目加入任意歌单或收藏。随机播放一轮内不重复，「上一首」按本轮历史回退；循环模式为「关 / 列表循环 / 单曲循环」三态，单曲循环在循环图标右侧亮起「1」角标。队列与歌单曲目都支持按住行拖拽排序（拖动时显示插入线），歌单页还可导入 / 导出 M3U8。

六种解码格式、算法 MIDI、整曲 PCM 缓存、图形 EQ、中英双语界面与 v0.3.1 的跳转等待修复均已接通；发布包与校验和见上方 Release 说明。

## 环境要求

- Windows 10/11 x64（仅构建、验证和发布 x64 版本，见[架构支持范围](docs/decisions/windows-x64-only.md)）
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

在 Visual Studio 的 **x64 Native Tools Command Prompt** 中执行：

```powershell
cmake --preset x64-debug
cmake --build --preset x64-debug
# Release（产物 out\bin\x64\music.exe，大曲库压测与发布用这个配置）
cmake --preset x64-release
cmake --build --preset x64-release
```

也可以用本机脚本：`bash out/build.sh`（Debug）或 `BUILD=x64-release bash out/build.sh`。首次配置 Release 前需单独跑一次 `cmake --preset x64-release`（要等 vcpkg 装依赖）。

首次配置会由 vcpkg manifest 自动安装 `sdl3[vulkan]`、`drlibs`、`stb`、`taglib`、`nlohmann-json`、`opusfile`、`harfbuzz[icu]`、`fontconfig`、`vulkan` 等依赖，安装目录为 `out/vcpkg_installed`。`taglib` 已通过 `overrides` 锁定到本机缓存中的 2.0，离线即可安装。

## 性能（10 万首曲库实测，Release）

曲库 JSON（约 40 MB / 10 万首）启动加载约 1.5 秒（解析 ~1.0s + 字段 ~0.2s + 排序 ~0.1s）；歌曲页 10 万行建列表 116ms、滚动稳定 60fps（vgui 虚拟列表，只实例化可见行）；专辑页分批铺卡（首批 120 张 + 「显示更多」，15ms）；艺术家页 4ms；搜索 10 万首 27ms。双击歌曲只把**同一张专辑的连续段**（上限 2000 首）放进播放队列，不会把整个曲库塞进去。加载慢的问题主要出在 Debug 的 `/Od`，`LibraryService.cpp` 单独开了 `/O2`；`MUSIC_LIB_PROFILE=1` 环境变量可输出各阶段耗时打点。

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
- `Ctrl+Z`：撤销最近一次移除（队列 / 歌单曲目 / 整张歌单）
- `Ctrl+T`：循环切换配色主题（暗色 / 亮色 / 深空蓝 / 森林绿 / 暗紫 / 曜石黑 / 淡粉红）
- `Ctrl+Q`：退出
- `Esc`：清空搜索 / 取消列表选择

曲目列表（歌曲页 / 队列页 / 歌单详情）支持右键菜单：播放、加入下一首队列、添加到队列、加入「我喜欢的音乐」、加入指定歌单、从队列移除、从歌单移除、复制文件路径、歌曲信息。列表行都带真实文件路径，标题与「艺术家 · 专辑 · 时长」优先取曲库标签，外部文件回退文件名。移除动作可以在撤销前用 `Ctrl+Z` 原位放回，删除歌单也能整份恢复（含曲目与 id）。

「加入下一首队列」按加入顺序临时优先播放，覆盖随机和循环。队列页显示下一首和待播数；当前曲播完或手动按「下一首」都会优先取出一首。临时队列播完后，主队列从原位置按当前规则继续。临时队列不存入歌单，也不跨重启保留。

搜索框输入有 150ms 防抖（回车立即生效）：连续敲键只重建一次列表，结果按「标题命中 → 艺术家命中 → 专辑命中」排序，并在标题下方显示命中数量。命中较多（≥3 首且能归出多组或多首标题精确命中）时按专辑分组：标题与搜索词完全一致的先单独置顶为「精确匹配」，其余按「专辑 · 专辑名 · 艺术家（N 首）」分段，组内按碟号 / 音轨号排序；命中太少或只归出一组时保持平铺，避免标题行比曲目还多。分组标题行只是视觉分段，不可选中、双击也不会播放。

歌单页可以新建 / 重命名 / 删除歌单、双击曲目播放整张歌单；队列页可清空队列或把当前队列另存为歌单。侧边栏「我的歌单」列出最近 6 个歌单，点击直接打开对应歌单。

当前支持 WAV、MP3、FLAC、OGG Vorbis（`.ogg` / `.oga`）、Opus（`.opus`；以 `.ogg` 结尾的 Opus 文件会自动识别）、**M4A（`.m4a`）与 WMA（`.wma`）**——后两者走 Windows Media Foundation 系统解码，无第三方二进制。裸 ADTS `.aac` 未收录：MF 的 ADTS 媒体源实测会在第 ~3 帧后提前报 EOS；AIFF 无内置 MF 媒体源，均不收录。音量、位置与播放状态由底部播放栏实时显示；播放栏标题与封面都按当前曲目路径回曲库取，标签读不到时回退解码器结果与文件名。

**均衡器**：十段图形 EQ（31 Hz–16 kHz，±12 dB，RBJ peaking 双二阶级联）与前级增益，附 8 个预设（平直/流行/摇滚/爵士/古典/电子/低音增强/人声，带提升的预设自动配负前级防削波）。v0.2.1 起配置移入独立弹出对话框：播放器栏桌面歌词图标旁的「均」按钮（窗口宽度 ≥ 900 时显示）或设置页「打开均衡器…」入口打开；十一段（前级 + 10 频段）**竖排**滑杆，每段底端带可直接输入的 dB 数值框，拖动与输入都即时生效；数值框只接受十进制数字、一个小数点和前导负号，其它字符即时剔除，超出 ±12 dB 会夹取并回写为范围边界值（`-`、`.` 等输入中前缀会保留）。设置随 `playback.json` 持久化；播放中改参数会丢弃音频流里用旧系数处理的积压数据、从当前听感位置即时重填，不会有约 1 秒的听感延迟（位置连续，不跳秒）。关闭时逐位直通。`MUSIC_EQ_DIALOG_TEST=1` 配合 `--smoke-test` 可无头验证对话框构建、竖排滑杆/数值框与 modal 生命周期，并断言数值框的字符过滤、±12 dB 夹取与输入中前缀保留。`--dsp-test` 对中心增益、频段隔离、前级、限幅做纯数学自测；`--audio-test` 校验播放中切换 EQ 后位置连续。

**交叉淡化**：设置页可开启（默认关闭）并调 0.5–12 秒淡化时长。当前曲目临近结尾时，下一首提前淡入、本曲淡出，两首无缝重叠——走双 SDL 音频流混音，两首采样率不同（如 MP3 44.1 kHz → Opus 48 kHz）也能平滑过渡；均衡器对两路各自生效，转正后滤波状态无缝接管。随机模式会提前抽选下一首参与淡化（一轮内仍不重复）；单曲循环表现为无缝自我衔接，且不重复记播放历史。手动切歌 / seek / 停止会立即取消进行中的淡化。`--crossfade-test` 用两段不同采样率的正弦波验证无缝切歌、不经「结束」状态与第二首自然播完。

**波形进度条**：主界面和歌词页都支持后台生成当前曲目的双声道峰值，已播放部分用主题色标出。拖动时预览时间和波形位置，松手才跳转，键盘操作与原进度条相同。最多保留当前曲目的 1024 个峰值，不写缓存。支持本地固定盘上的常规 WAV、MP3、FLAC 和 Opus；生成期间、其他格式（如 RF64、M4A/WMA 和 Ogg Vorbis）、网络或符号链接路径、解码帧数不符、超出时长或资源预算时仍用普通进度条。`--waveform-test` 覆盖峰值时间轴、截断回退和换曲丢弃旧结果。

窄窗口下，进度条与两端时间单独占一行，播放键和音量留在上方。`--smoke-test` 检查 100%／150%／200% 缩放下的宽窄布局、焦点与鼠标命中。

**歌词页**（参考酷我音乐「歌词写真」）：点顶栏「歌词」、点播放栏封面或按 `L` 进入全屏沉浸页——隐藏顶栏与侧边栏，保留底部播放控制；左上角有 ← 箭头「返回主界面」，也可按 `Esc` 或再按 `L` 返回进入前的页面。左侧是大封面与曲目信息（曲库标签 → LRC `[ti:/ar:/al:]` → 解码器标题），右侧是随播放位置自动滚动的歌词：当前行放大变蓝、上下按距离渐隐，平滑推到视口中线；点击任意一行即 `seek` 到该句，手动滚动后暂停自动跟随 3 秒。无歌词时显示「暂无歌词」与放置说明，切歌（含交叉淡化转正）会自动换成对应文件。

把歌词文件与音频放在**同一目录并使用同名文件**，如 `歌曲.flac` 和 `歌曲.krc`。也查找 `Lyrics/`、`lyrics/` 子目录与常见大小写扩展名。LRC 支持 UTF-8 / GBK(CP936) / UTF-16 BOM、`[mm:ss.xx]` 与 `[mm:ss:xx]`、一行多个时间标签（含翻译双行）和 `[offset:±ms]` 校正。

**逐字歌词**：支持增强 LRC（如 `[00:01.00]<00:01.00>你<00:01.80>好<00:02.20>`）和本地二进制 `krc1`。歌词页和桌面歌词按真实字词时间和停顿染色；跳转和暂停以实际播放位置为准。**增强 LRC → 有效 KRC → 普通 LRC → 内嵌歌词**：已有逐字 LRC 不会被覆盖，损坏或超限的 KRC 不会挡住普通 LRC。KRC 原文件和解压文本各限 1 MiB；本版只读原文，不读取 KRC 内置的翻译和注音，也不联网下载歌词。

没有可用的同名歌词时，从音频标签读取内嵌歌词，如 ID3 `USLT`、MP4 `©lyr` 或 Vorbis Comment 的 `LYRICS` / `UNSYNCEDLYRICS`。两种歌词窗口共用后台读取结果。内嵌的增强 LRC 也支持逐字；纯文本或只有部分行带时间戳的歌词只在歌词页静态显示，可手动滚动，不随播放高亮、也不响应点击跳转。此处不读取二进制 ID3 `SYLT`。歌词文本和时间标签展开后的正文各限 1 MiB，最多 4096 行。`--lyrics-test` 覆盖逐字、文件优先级、损坏及超限回退。

**频谱可视化**：歌词页底部（播放栏上方）是一条全宽实时频谱条，用的是**真实音频 FFT** 而不是随进度摆动的动画。引擎在 EQ 处理之后、送入 SDL 流之前取交错立体声 PCM，按 2048 点 Hann 窗 + Radix-2 FFT、1024 帧 hop（50% 重叠）算出 64 个对数频段（30 Hz–18 kHz）的 dB 能量。喂料比听感超前约 1.5 秒，因此每帧频谱都带「这段 PCM 在曲目里的时间」标签，UI 读取时按当前可听位置取不晚于它的最新一帧——鼓点与柱子严格同步，不会抢拍。

绘制走 `VGUI_CUSTOM` 矢量回调（无需每帧上传纹理）：低频主题蓝 → 中频青 → 高频紫渐变，圆角柱 + 柱顶高光 + 峰值保持帽 + 底部淡倒影；数值上升快、下降慢地平滑，暂停 / 停止 / 播完自动衰减归零，无声音时显示一排淡色待机点。换曲、seek、单曲循环重播与交叉淡化转正都会清空频谱帧历史，避免旧曲混入。`--spectrum-test` 覆盖频段定位（100 Hz / 440 Hz / 4 kHz 峰值有序）、静音、白噪声、非有限输入钳制与按可听时间取帧的时间轴对齐。

## 曲库数据与持久化

曲库不依赖数据库服务，全部保存在一个 JSON 文件中（使用 vcpkg 的 `nlohmann-json`，header-only）：

- 默认路径：`%APPDATA%\music\MusicPlayer\library.json`（由 `SDL_GetPrefPath` 创建）。
- 便携模式：在程序目录放一个空的 `portable.flag`，数据改放 `.\data\library.json`。
- 内容：`schema_version`、`saved_at`、`folders[]`、`tracks[]`；每首曲目含路径、标题、艺术家、专辑、专辑艺术家、流派、年份、音轨号、碟号、时长、`cover`、采样率、声道、比特率、文件大小、mtime 等字段。中文按 UTF-8 原样保存。
- 封面缓存在 JSON 同级的 `covers/`：文件名是 `path + size + mtime` 的 FNV-1a 哈希（纯 ASCII），`tracks[].cover` 只存文件名而非绝对路径，方便整包迁移；文件变化会自动产生新 key。无封面写同名 `.none` 哨兵，避免每次扫描重复解析标签。专辑封面取该专辑内第一首带封面的曲目。
- 封面**纹理**（GPU）另有 LRU 上限 64 张（约 16 MiB）：每次重建内容区递增一个轮次号，建完页面后回收「本轮没用到」的旧纹理；播放栏正在显示的封面单独用 key 钉住，永不回收。专辑页一次建出的卡片纹理还挂在控件上，不参与本轮回收，切页后自然回落。
- 解码后的封面**RGBA**（CPU）也有 LRU 上限 64 张（约 16 MiB）：命中时直接复用解码结果，不重读 PNG；淘汰最久未用的条目，磁盘 PNG 始终是权威副本。重新生成缓存文件或切换曲库会按 key 失效，设置页「曲库」卡片显示常驻张数、上限与累计回收数。
- 元数据由 TagLib 读取（ID3 / Vorbis Comment / RIFF INFO / FLAC 等），标签缺失的字段由文件名启发式补齐；时长等信息缺失时再由解码器兜底。
- 写入采用「临时文件 → `.bak` 备份 → 原子替换」；主文件损坏时启动会自动回退到 `.bak`。
- 增量判断按 `路径 + 文件大小 + mtime`：未变化文件直接复用旧记录、跳过解码（连封面 stat 都省掉）；目录临时不可达（如移动硬盘断开）时保留记录并标记 `missing`，不会误清空曲库。
- `missing` 曲目在歌曲页 / 队列页 / 歌单详情里用琥珀色文字 + 「· 文件缺失」后缀标出，鼠标悬停显示完整路径；点播放不会真的去开解码器，而是提示「文件缺失，无法播放：<标题>」，当前播放项保持不变。设置页「曲库」卡片会统计「其中 N 首文件缺失」。
- 缺失曲目可以「重新定位」：右键菜单选「重新定位…」，指到文件的新位置。曲库保存成功后才把歌单、播放历史和队列里的旧路径换掉，入库时间和播放次数保留。曲库没能保存时保留旧记录；若只有播放数据没保存，应用会说明，并在后续定时保存时再试。扫描未刷新、目标不存在、不是音频或已被另一条记录占用时，会拒绝定位并说明原因。
- 扫描分两阶段：先串行枚举目录 + `stat` 建任务表，再由线程池（默认 `min(4, 硬件并发)`，文件数 <8 时单线程）并行读标签与生成封面。环境变量 `MUSIC_SCAN_THREADS=1` 可强制串行（机械盘限流或性能对比）。160 首带内嵌封面的 MP3 实测：串行 8.6s → 2 线程 4.7s → 4 线程 3.0s。
- **扫描深度**：设置页「曲库」卡片可切换「扫描包含子文件夹」（默认递归）与「仅顶层目录」，切换后立即重扫并在「扫描结果」页展示差异——仅顶层时子目录曲目按「移除」处理，重新开启即恢复入库。开关状态随 `library.json` 持久化（`scan_recursive` 字段）。
- **扫描目录管理**：设置页「曲库」卡片列出全部扫描目录，每个可单独「移除」——目录下的曲目在补扫时按「已移除」清掉（与目录临时不可达的 `missing` 保留语义区分开）；「清空曲库」一次移除全部目录（确认框提示规模，磁盘文件不受影响，重新扫描即恢复）。中途移除会自动补扫，扫描结果页可见差异。
- 「扫描曲库」的文件夹对话框可一次选中多个文件夹；扫描进行中再次点扫描会在本轮结束后自动补扫一轮（不会丢请求）。多个根目录嵌套重叠时同一文件只入库一次。
- **扫描结果页**（侧边栏「扫描结果」）：每次扫描完成后自动跳转（全屏歌词页不打断），显示概要（新增 / 更新 / 移除 / 未变化 / 耗时 / 已监视目录数 / 曲库格式分布）与按「新增 / 更新 / 移除 / 缺失」分组的曲目明细（格式 + 完整路径 tooltip，移除与缺失为琥珀色）；每类明细最多 500 条，超出补「还有 N 首…」。如果曲库文件未能保存，本轮结果仍可在当前会话查看；结果页会提示失败，并可用当前目录配置直接「重试扫描」。明细不持久化，重启后显示引导文案。
- 设置页「曲库」区块可查看曲目数、目录数与数据文件位置。

## 歌单、播放历史与播放恢复（M4）

歌单 / 历史 / 播放现场与曲库分开存放，避免高频变更反复重写几万首曲目的 `library.json`：

- 默认路径：`%APPDATA%\music\MusicPlayer\playback.json`；便携模式 `.\data\playback.json`（与 `library.json` 同目录）。
- 沿用曲库的写入策略：nlohmann-json、`schema_version`、`.tmp` → `.bak` → 原子替换，主文件损坏自动回退 `.bak`，中文路径与名称按 UTF-8 原样写入。
- 结构：`playlists[]`（`id` / `name` / `favorite` / `created_at` / `tracks[]` 路径）、`history[]`（`path` / `title` / `played_at` / `play_count`，最多 200 条、头部即最近播放）、`session`（`queue[]` / `current_index` / `position_ms` / `volume` / `shuffle` / `repeat` / `muted`）。
- 内置「我喜欢的音乐」自动创建，不能重命名或删除。歌单只存曲目路径、不存元数据副本；曲库里没有的文件也能播放（标题回退文件名）。
- 落盘时机：歌单 / 收藏 / 队列结构变化立即写入；播放进度、队列、音量、模式每 5 秒节流写入，并在退出时强制保存。`--smoke-test` 不读写用户数据文件。
- 启动恢复：队列、当前曲目、音量、随机与循环模式立即恢复；默认**不自动出声**，按播放键（或空格）从上次保存的位置继续。手动切歌一律从头播放。`session.repeat` 写 0/1/2（关 / 列表 / 单曲），旧文件的 `1` 会被读成列表循环。
- 随机播放一轮内不重复，播完一轮在开启循环时自动开始新一轮；「上一首」按本轮播放历史回退，而不是队列前一行。
- 循环三态：关闭时播到队列末尾停止；列表循环回到队首；单曲循环原地重播，**不重复记播放历史**（避免挂机把播放次数刷爆）。
- 拖拽排序：队列页和歌单详情都支持按住某一行拖动，松手处画出插入线；拖到列表空白处等于移到末尾。当前播放曲目跟着一起搬家，不会因为排序切歌。
- M3U 导入导出（歌单页工具栏，作用于当前选中歌单）：导出写 UTF-8 + BOM 的 `.m3u8`，含 `#EXTM3U` 与 `#EXTINF`（艺术家 - 标题 + 时长，供其它播放器显示）；导入按播放列表所在目录解析相对路径，兼容 Windows 下存成 GBK 的 `.m3u`，并统计「导入 / 缺失 / 重复」。
- 导出**优先写相对路径**：与列表文件在同一目录树内的曲目写成相对路径（分隔符统一为 `/`），整个音乐文件夹搬走或拷到另一台机器仍然打得开；跨盘或需要 `../..` 跳出时才退回绝对路径。保存对话框默认落在曲库目录，导出提示会说明这次是「相对路径，可整包搬移」还是「绝对路径，换机器需重新定位」。
- 撤销移除（`Ctrl+Z`，只保留最近一次）：从队列或歌单移除的曲目按原索引放回；歌单详情的「清空歌单」整批恢复（带回清空前的完整曲目顺序，正在播放的歌不受影响）；删除的歌单整份恢复（原 id、名称、曲目顺序），恢复后新建歌单不会撞号。队列页 / 歌单页的提示行与删除确认框都写明了这条快捷键。
- 设置页「播放数据」区块可查看歌单数、历史条数、累计播放次数与数据文件位置。

**低延迟试用**：在「设置 → 外观」开启「降低界面延迟（1 帧在途，试用）」，退出后重新打开播放器生效。仅 Vulkan/VSYNC 使用单在途帧，默认仍为 2 帧；这不是限制帧率。开关关闭后重启即可回退，设置页会显示本次运行状态。

如果开启后进不了设置，先退出原播放器，再在程序目录运行以下命令。本次使用默认帧数、不抹掉偏好，进入设置后可关闭试用：

```powershell
cmd.exe /d /c "set MUSIC_GPU_DEFAULT_FRAMES=1&& .\music.exe"
```

实现范围与验收见 [Vulkan 单在途帧试用约定](docs/decisions/gpu-frame-trial.md)。

**中英双语界面（i18n）**：设置页「外观 → 界面语言 / Language」点「中文」或「English」即时切换整个界面，选择随 `playback.json` 的 `language` 字段持久化。实现基于 vgui 的字符串表：中文原文作 key，`src/i18n/I18n.cpp` 登记约 450 条英文译文；静态标签/按钮由 UI helper 统一翻译，动态文案（含数量、歌名、歌单名的提示）在拼接点逐段翻译，中文标点（「」（））在英文下换成半角。未登记的文案（图标字形、用户数据如歌名/艺术家）自动原样显示，不会因为漏翻而破版。切换语言沿用主题切换的整树重建机制，队列、播放位置、滚动位置全部保留。`MUSIC_I18N_TEST=1` 配合 `--smoke-test` 可无头断言词条表加载、中英切换、模板翻译、回退与持久化。

**描边按钮裁剪修复**：34px 描边按钮放在固定高度面板里时，父行高若只比按钮高 1–2px，1px 边框（含抗锯齿）会被父面板裁掉，底边显示不全。全站按钮行统一把行高提到 44px（上下各留 5px）并设 `VGUI_ALIGN_CENTER`；桌面歌词配色行的可点击色块同理把父行 26→44、色块容器 22→32。顶栏 58px、卡片内带 padding 的按钮不受影响。

## MIDI 播放与调音（实验）

MIDI 固定使用**自研算法合成**：`MidiBackend.h` 定义 `IMidiRenderer`，`AlgoMidiRenderer` 是唯一实现。代码里没有 FluidSynth、SoundFont、动态加载或 `midi-runtime/`；发布包只含 exe、文档与许可证。冷启动即时，任意方向 seek 只重放事件，无需重建音色。输出统一为 48 kHz 交错立体声 float32，EQ / 频谱 / 交叉淡化 / 歌词页频谱全部复用。通道 10（GM 打击乐）走鼓组合成，其余通道按 GM program / 8 映射到 16 族。

此前 A/B 试听确认算法音色可接受，因此音色库路径已从代码与发布包中整体移除，不再有可切换后端或用户自备运行时。

**跳转等待、状态快照与快速状态重建**：PCM 缓存未写满时，后台解码器的 MIDI 源要定位到目标帧。原先 seek 会逐帧合成 `[0, target)` 的音频再丢弃，4 分钟曲子跳到中点要等十几秒。现在改了两层：

- `AlgoMidiRenderer` 每 5 秒保存一次渲染状态快照（`frame` / `event` / `released` / 16 通道状态 / 全部 voice 相位与噪声种子），上限 512 个（约 4 MB）；调音变化或换曲时作废。
- seek 不再合成被丢弃的音频，而是 `fast_advance()` 只调度事件 + 闭式计算声部状态：相位按 `elapsed` 解析推进，低通取稳态，鼓组相位用主频积分近似。复杂度从 O(目标帧数 × 声部数) 降为 O(事件数 + 声部数 × 谐波数)，与跳转距离无关。快照命中时只需调度最近 5 秒内的事件，进一步缩短用时。

代价是跳转点的相位起点与顺序播放不同，**不保证逐样本一致**；但音符、频率、包络、音量都正确，RMS 与过零密度实测几乎相同，听感一致。实测 `onestop.mid`（247.9 秒 / 12463 事件）冷启动跳到中点：**24.2 秒 → 1.4 ms**（Release）。

调音参数与试听：

- 16 个音色族对应 GM 的十六组（钢琴、电钢琴、风琴、吉他、贝斯、弦乐、铜管、簧片、长笛、合成主音、合成铺底、合成效果、民族、打击乐、音效、鼓组），每族保留独立参数。
- 每族 11 项可调参数：谐波数、亮度、失谐（cent）、颤音深度/速率、起音/衰减/延音/释放、声像、电平；全局还有 A4 基准（400–500 Hz）、十二平均律/纯律/五度相生与总音量。
- 按滑杆档位计算，每族约 **10^22.4** 种组合，16 族合计约 10^23.6 种；默认值按各乐器族的听感分别设定。
- 参数写入 `playback.json` 的 `midi_tuning`，与均衡器一样由 5 秒节流写盘带走。旧版本写过的 `midi_backend` 键会被读取时忽略、保存时不再写回；调音作用于其后播放的 MIDI 曲目。
- 用法：设置 → MIDI 调音（实验）→ 选族、调参 → 「生成试听 WAV」，产物在 `out/midi-tune/preview-<族号>.wav`。文件名故意只用 ASCII：Windows 下窄路径里的 UTF-8 中文会被按本地代码页解释。

算法音色是公式合成，听感偏电子，钢琴独奏类曲目会明显区别于采样音色——这是取舍，不是缺陷。推荐先按族试听再决定是否长期使用。

**算法试听素材**：`--midi-demo-test` 用一段 4 小节 C–G–Am–F 的多声部示范 MIDI（钢琴旋律 + 弦乐 + 贝斯 + 鼓）渲染 `out/midi-demo/algorithm.wav` 与 `demo.mid`，WAV 归一化到 -1 dBFS；同一份 MIDI 也可在播放器里直接打开试听。

```powershell
.\out\bin\x64\music.exe --midi-demo-test
```

无头自测：`--midi-tune-test` 校验参数钳制、律制音高差异、渲染确定性、族间/参数间音频差异、JSON 往返并生成 16 个试听 WAV；`--midi-algo-test` 校验算法渲染真实 SMF、seek 回到曲首逐样本一致、目标处 seek 的音频特征一致、调音改变声音、Decoder 从打开到播放全程无外部依赖：

```powershell
.\out\bin\x64d\music.exe --midi-tune-test
.\out\bin\x64d\music.exe --midi-algo-test
```

`--midi-algo-test` 还构造跨两个快照间隔的长 MIDI，断言快照已生成、seek 快进帧数 ≤ 一个间隔、且与线性渲染的音频特征（RMS + 过零密度）一致。实测任意 MIDI 的中段 seek 用 `--midi-seek-bench <路径>`，输出总帧数、线性渲染耗时、seek 耗时、重放帧数、音频特征一致性，并单独测"冷启动直接跳中点"；例如 4 分钟 / 12463 事件的曲子，冷启动 seek 从 24.2 秒降到 1.4 ms，音频特征 `sig=ok`。

旧标志 `--midi-backend-test` / `--midi-ab-test` 仍作为兼容别名接受，输出已改为算法后端自测与示范渲染。

## 整曲 PCM 缓存（FLAC / MP3 / MIDI）

FLAC、MP3 与 MIDI 首次播放时会在后台线程**全速解码整曲**，写入 `hz::mfile_t` 内存映射的临时文件；播放线程只读映射区。由此：

- **跳转是 O(1)**：`seek()` 只改游标，不再线性重解码 MP3、也不再从头重放 MIDI 事件；跳到已缓存区间立即出声。
- **优先解码播放头后方**：后台还在解码时 seek，会把播放头位置作为新的起点，先解 `[播放头, 曲末)`，再回头补 `[0, 播放头)`；已解码区间用合并区间集合记录，重复跳转不会重复计数。
- **首播边解码边播**：后台解码领先播放位置，播放不必等整曲解完；播放线程只读取覆盖当前游标的已解码区间，未就绪时短暂等待后台线程。
- **进度条解码矩形**：播放栏进度条底部有一条半透明色带，按已解码区间分段显示；冷启动跳转后能看到播放头右侧先亮起。色带端点按**控件整条宽度**映射（`x + fraction * w`），与灰色滑轨等长；早先误用滑钮中心的可动范围，两端各短一个 `knob_radius`，已修正。
- **关闭再打开不二次解码**：缓存文件按曲目身份（路径 + 大小 + 修改时间，MIDI 另含影响声音的调音参数）做 key，完整缓存跨进程保留；重开同一曲目直接命中。改调音或改文件会生成新 key。
- **单曲槽位**：同一时刻磁盘上只保留当前曲目的缓存（crossfade 期间两份并存，旧曲停止后回收），不会随曲库增长。缓存目录在便携模式下为 `data/pcm-cache/`，否则在 `playback.json` 同目录的 `pcm-cache/`。

缓存只加速播放；均衡器、频谱、交叉淡化、歌词页频谱都读同一份 float32 数据。后台解码失败时自动回退到原来的流式路径，不会导致播放失败。

自测 `--pcm-cache-test` 校验：首次建缓存、二次命中逐样本一致、seek 后 PCM 与顺序读一致且耗时远低于重新解码、改调音触发新缓存：

```powershell
.\out\bin\x64d\music.exe --midi-demo-test
.\out\bin\x64d\music.exe --pcm-cache-test
```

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

测试产物为 `out/library-test.json`（含 `.bak` 备份）与 `out/covers/`，退出码 0 表示全部校验通过。自测会打印每首曲目的时长、年份、音轨号、碟号、比特率与专辑艺术家，并校验：所有曲目都有时长与音频参数；带封面的曲目都能读回 256×256 缩略图且 JSON 往返不丢；二次增量扫描不重复生成封面；中文文件名的同目录 `cover.png` 回退能正确提取与解码；「重新定位」把记录指向新路径后可读、入库时间不变，且拒绝不存在的文件、非音频文件与已被占用的路径；`scan_async` 连续触发（含线程退出后再次启动与扫描中补扫）不再 `std::terminate`；嵌套根目录扫描同一文件只入库一次；扫描深度开关（递归 ↔ 仅顶层）切换后曲目随之增减且状态持久化；移除扫描目录后其曲目按「已移除」清理、目录临时不可达（改名模拟）仍按 `missing` 保留；扫描报告（`ScanReport`）分类明细与统计一致；另建独立样本验证封面内存 LRU 的 64 张上限、命中计数、淘汰后从磁盘重载，以及缓存文件重建后的按 key 失效。

带中文标签的多格式样本在 `out/tag-samples/`（由 ffmpeg 生成，覆盖 MP3 / FLAC / OGG / WAV / M4A），用于验证标签读取与中文路径播放。其中 MP3 / FLAC 带内嵌封面（`out/cover-source.png` 生成的彩条图）；本机 ffmpeg 构建不支持 OGG 封面流，OGG / WAV 保持无封面，用于验证无封面哨兵与占位回退。Opus 样本在 `out/opus-test/`（3 首中文名 `.opus`，用于 `relocate` 等需要多个文件的断言）：

```powershell
.\out\bin\x64d\music.exe --library-test .\out\tag-samples
.\out\bin\x64d\music.exe --library-test .\out\opus-test
$env:SDL_AUDIODRIVER = 'dummy'
.\out\bin\x64d\music.exe --audio-test .\out\tag-samples\中文 OGG.ogg
.\out\bin\x64d\music.exe --audio-test .\out\test-tone.opus
```

无头 M4 播放数据自测（歌单 CRUD / 收藏 / 中文路径往返、历史去重与上限、会话恢复、`.bak` 回退、`schema_version` 拒绝、循环模式 0/1/2 往返、队列内移动、M3U8 读写与相对路径解析与相对路径导出、换路径后歌单/历史/队列的批量改写）：

```powershell
.\out\bin\x64d\music.exe --store-test
```

产物为 `out/store-test.json`，退出码 0 表示全部断言通过；`out/store-test-bak.json` 与 `out/store-test-future.json` 在测试结束时自动清理。

无窗口音频内核测试（播放 → 暂停 → seek → 结尾判定 → 停止）。结尾判定会等设备把尾部缓冲放完，要求位置到达 `duration - 60ms` 以内且状态为 `ended`，防止「播完不切歌」回归：

```powershell
$env:SDL_AUDIODRIVER = 'dummy'
.\out\bin\x64d\music.exe --audio-test .\out\test-tone.wav
```

`--audio-test` 会额外打印 `decoded ranges`，便于确认跳转后优先解的是播放头后方。退出压力自测反复在后台解码中停止并销毁引擎，最后调用 `SDL_Quit()`，覆盖缓存 worker join / 映射释放以及 SDL 自身路径缓存的释放（曾因误 `SDL_free(SDL_GetBasePath())` 导致退出时堆损坏）：

```powershell
.\out\bin\x64d\music.exe --exit-stress-test .\out\long-priority.mid
```

无窗口交叉淡化测试（自动生成两段不同采样率的正弦波，1.5 秒淡化连续播放，验证无缝转正与自然结束）：

```powershell
$env:SDL_AUDIODRIVER = 'dummy'
.\out\bin\x64d\music.exe --crossfade-test
```

无头歌词自测（LRC 多时间标签、编码和交错翻译；增强 LRC 与 KRC 的逐字时间轴、同名文件／内嵌优先级，以及损坏和超限回退）：

```powershell
.\out\bin\x64d\music.exe --lyrics-test
```

无头频谱自测（FFT 频段定位、静音、白噪声、削波/NaN 输入钳制、带时间戳帧的可听位置对齐与 reset）：

```powershell
.\out\bin\x64d\music.exe --spectrum-test
```

自测会在 `out/lyrics-test-media/` 造一对中文名假音频 + 歌词并**自动删除**，不会污染 `--library-test out` 的全量扫描。

崩溃转储自测（触发空指针异常，`%APPDATA%\music\MusicPlayer\dumps\` 下应出现 `.dmp`；`std::terminate` 路径同样覆盖）：

```powershell
.\outindd\music.exe --crash-test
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
- 界面图标：`vgui_render_target` 离屏矢量烘焙（48×48，2× 逻辑尺寸覆盖 200% DPI），矢量命令一次烘焙成纹理，任意缩放锐利。
- 可执行文件：`assets/app.rc` 引用 `assets/icons/app.ico`，编译时由 RC 打进 exe。

修改图标绘制后重新生成 `.ico`：

```powershell
cmake --build out/build/x64-debug --target music_icon_tool
.\out\bin\x64d\music_icon_tool.exe assets\icons\app.ico
```

## 依赖说明

- 依赖清单位于 `vcpkg.json`，使用 baseline `45f9f39362a4c52e2b1fbe57b7e649db7f3d96d4`。
- `CMakePresets.json` 通过 `VCPKG_ROOT` 使用 vcpkg 工具链，triplet 为 `x64-windows-static`。
- 解码使用 `dr_wav` / `dr_mp3` / `dr_flac`（vcpkg 的 `drlibs`，header-only）、`stb_vorbis`（vcpkg 的 `stb`，OGG Vorbis）、`OpusFile::opusfile`（vcpkg 的 `opusfile`，Opus）与 Windows Media Foundation SourceReader（M4A/AAC，`mfplat`/`mfreadwrite` 系统库）。流式读取，Windows 中文路径统一走 `_wfopen`：stb_vorbis 直接吃 `FILE*`，opusfile 则通过自定义 `OpusFileCallbacks`（read / seek / tell / close）包装 `FILE*`；MF 直接吃宽字符路径。
- 音频标签使用 vcpkg 的 `TagLib::tag`。`vcpkg.json` 通过 `overrides` 把 taglib 锁在 **2.0**：该版本在本机 vcpkg 缓存中已有源码与二进制，可完全离线安装；baseline 默认的 2.3.1 需要联网下载源码。TagLib 是 `LGPL-2.1-only OR MPL-1.1` 双许可，静态链接时按 **MPL-1.1** 分支使用即可（无需提供可重链接的目标文件）；发布合规的完整结论、依赖许可表与检查清单见 `docs/third-party-licenses.md`，许可证全文用 `bash tools/collect-licenses.sh` 收集到 `dist/LICENSES/`。
- 曲库与播放数据持久化都使用 vcpkg 的 `nlohmann-json`（各自一个 JSON 文件，原子写入 + `.bak` 备份），不依赖 SQLite；歌单 / 历史 / 播放现场在 `src/playback/PlaybackStore.cpp`。
- 封面使用 vcpkg `stb` 端口的 `stb_image` / `stb_image_resize2` / `stb_image_write`，实现集中在 `src/library/CoverArt.cpp` 单个编译单元，并用 `STB_IMAGE_STATIC` 等宏改为内部链接——vgui 依赖的 `libovg` 已展开过 `stb_image_write`，否则会出现 LNK2005 重复符号。所有图片读写走内存 + `std::filesystem::path`，中文目录安全。
- vgui 的 samples、editor kit、chart 和 install 在子目录集成时关闭，以缩短构建时间。
- 构建时会把 vcpkg 的 fontconfig 配置复制到 `out/bin/x64d/fonts/`，程序启动时通过 `FONTCONFIG_FILE` 指向它。

## Windows 系统集成（M6）

- **单实例**：重复启动会把要打开的文件转交给已运行实例并拉起其窗口；播放期间阻止系统休眠。
- **托盘**：SDL_tray 实现，播放/暂停、上一首/下一首、退出；**暂停淡出 / 恢复淡入**（约 70ms 斜坡防「啪」声）。
- **设备热插拔**：输出设备被移除时自动重建输出并恢复当前曲目与位置。
- **ReplayGain**：设置页开关；扫描时读取曲目的 RG 标签（FLAC/OGG Vorbis comment、MP3 TXXX、MP4 freeform），播放按曲目增益归一响度，交叉淡化两流各自系数、转正无缝接管。首次升级后旧曲库会自动重扫一遍标签以补齐 RG 值。
- **歌曲信息**（右键菜单）显示采样率 / 声道 / 比特率。

- **SMTC 系统媒体面板**：Windows 媒体浮层与锁屏显示曲名/艺术家/专辑/封面/进度，面板按钮与键盘媒体键（播放/暂停/上一首/下一首）可直接控制播放；封面取曲库缓存 PNG，换曲与交叉淡化转正都会同步面板。
- **资源管理器拖拽**：把音频文件/文件夹拖进窗口——音频入队并从第一个开始播放，文件夹加入扫描目录并自动补扫。
- **窗口状态记忆**：退出时把窗口位置/大小/最大化状态存进 `playback.json`，下次启动恢复（显示器不在了则保留默认位置）。
- **睡眠定时**：设置页可选 30/60/90/120 分钟，到点前 10 秒淡出并暂停。

## 打包（M7）

在仓库根目录从 `x64-release` 构建树生成 Windows x64 便携 ZIP（`music.exe`、文档和许可证）：

```powershell
cmake --preset x64-release
if ($LASTEXITCODE -ne 0) { throw 'x64 Release 配置失败' }
cmake --build --preset x64-release
if ($LASTEXITCODE -ne 0) { throw 'x64 Release 构建失败' }
cpack -G ZIP --config out/build/x64-release/CPackConfig.cmake -B out/package
if ($LASTEXITCODE -ne 0) { throw 'x64 ZIP 打包失败' }
# 产物 out/package/music-<版本>-win-x64.zip，解压即用
```

正式发布前，从新生成的 ZIP 解压 `music.exe`，用 `dumpbin /headers` 确认机器类型为 `8664 (x64)`。不要从旧构建树打包，也不要仅凭 ZIP 文件名确认架构。

崩溃转储：未处理 SEH 异常与 `std::terminate` 会把 minidump 写到 `%APPDATA%\music\MusicPlayer\dumps\`（`--crash-test` 可人工验证）。

完整产品与技术规划见 [`docs/player-plan.md`](docs/player-plan.md)；第三方许可证与发布合规见 [`docs/third-party-licenses.md`](docs/third-party-licenses.md)。
