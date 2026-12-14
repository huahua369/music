# MIDI 默认音色与发布合规

2026-12-11 · 用户决定：先定默认音色与发布合规。

## 决定

- 产品默认音色固定为 **MuseScore_General 0.2.0 SF3**（39,900,972 B，SHA-256 `5b85b6c2c61d10b2b91cddd41efcce7b25cd31c8271d511c73afafbef20b6fa3`）。MIDI 运行时以 `midi-runtime/default.sf3` 随包提供，加载前校验该哈希；自定义 PCM SF2 仍按现有 gate 校验，被拒后只回退到该默认。用户导入的 PCM SF2 只存在本机，不进入发布包。
- **Gervill 固定 SF2 不进入下载包或便携 ZIP**。其生成器/Writer 为 GPLv2-only + Classpath，但独立导出 SF2 的权利链尚未闭合（见本机审计草稿）；它只保留为本机原型候选。若以后采用，必须作为独立 GPLv2 资产交付完整对应源码（生成器修订件、补丁、writer 及其依赖边界、导出器、构建脚本、固定 JDK 来历与校验），并完成合规复核；或改用明确授权的音色。
- MIDI 运行时采用**独立动态目录**：`midi-runtime/` 放 `default.sf3`、FluidSynth 2.6.3、libsndfile 1.2.2、vorbis/ogg/FLAC/opus 与 MSVC 运行库；`music.exe` 仍为 MIT，MIDI DLL 通过 `LoadLibrary` 加载，保持可替换，不静态链接进 exe。
- **不降低延迟门槛**：未准备冷首播 `<150 ms` 与未准备 seek `<100 ms` 继续有效。SF3 首次 PCM 实测 3.3–5.3 s（gate 约 0.1 s、load 1.4–3.4 s），不满足冷首播；Gervill 小音色冷启动探针 110–177 ms、复用设备 68–148 ms，但被许可阻塞。MIT 派生的 GM-lite 候选已使冷首播降到约 90–106 ms，但未准备 seek 仍为 337–406 ms（见下），因此 **MIDI 正式发行继续阻塞**；后台准备/复用 SF3（准备约 3.5 s，之后请求约 71 ms）只能改善体验，不能算“未准备首播”。
- 发布合规口径：
  - MuseScore_General：MIT；随包附 License、Sample Sources、VERSION，保留 FluidR3 / FluidR3Mono / MuseScore 及贡献者致谢；不得去掉声明。
  - FluidSynth 2.6.3 / libsndfile 1.2.2：LGPL-2.1；动态链接，附许可证全文、对应源码或书面要约、可替换 DLL 说明。
  - vorbis / ogg / FLAC / opus：BSD-3-Clause；保留版权与许可声明。
  - MSVC 运行库：按 Microsoft 可再分发条款随包，保留通知。
  - 发布包不得含 Gervill、探针 EXE、测试夹具、本地 install 树或未授权音色；`music.exe`、MIDI 运行时与许可证包分目录放置。
  - 更新第三方许可证文档与发布检查清单；MIDI 通知纳入许可证收集。

## 理由与复核

- 默认选择 SF3：MIT 许可链清楚，原型已按固定 SHA-256 验证，GM 覆盖和音色质量优于合成小音色；代价是 39.9 MB 体积和加载时间。
- 不选 Gervill：审计草稿的结论是“暂不把固定 SF2 放入下载或便携 ZIP”。生成器/Writer 的 GPL 授权不等于独立导出资产已获授权；保守的 GPLv2 交付路径需要完整对应源码和合规确认。以当前材料直接分发会把未闭合的权利问题带进发布包。权利边界可复核 OpenJDK jdk21u 的 `EmergencySoundbank.java` / `SF2Soundbank.java`、GPLv2 文本与 FSF GPL FAQ 的 GPLOutput / MereAggregation 条目；本机审计与源码范围草稿记录了逐块解析、Gervill 重建与 26 个类的来源核对，但没有形成权利方许可。
- 不采用“先发 SF3、以后再换小音色”：更换默认资产会改变默认哈希、通知、许可证包和延迟验收，等于重新定版；先把默认固定，小音色作为替换候选单独验证。
- 延迟数据来自本机原型记录（`sf3-cost/pilot.log`、`midi/final-perf.txt`、`midi/exact-perf.txt`、`midi-small-default/gervill-cold/measurement.jsonl`）与原型 README 的 Realtek 表。门槛来自 [平台范围：仅支持 Windows x64](windows-x64-only.md)。
- 发布形态：现有 `music.exe` 仍只有系统 DLL 依赖；MIDI 运行时不进入导入表，`dumpbin -dependents` 的现有检查不变。LGPL 动态链接避免静态重链接义务，但要求 DLL 可替换并附源码或要约。

## 验收

- 干净 Windows x64 离线：默认 SF3 下 MIDI 正常；缺 `libfluidsynth-3.dll`、`sndfile.dll`、`default.sf3` 时 WAV 仍能播放；错架构 DLL 被拒绝；哈希与通知一致；包内无探针/夹具/本地 install 树。
- `default.sf3` 的 SHA-256 固定；`bankcheck`、`selftest` 通过；被拒的自定义 SF2 回退到默认。
- 许可证包包含 MIT / LGPL / BSD / CRT 材料与源码获取方式；不存在 GPL 资产（Gervill 不在包内）。
- 延迟：未准备冷首播 `<150 ms`、未准备 seek `<100 ms` 未满足前，MIDI 不进入正式发布；若采用新的小音色或 Gervill 权利链闭合，重新跑本机/干净机验收并更新本文。

## 候选：MIT 派生 PCM 小音色（GM-lite，仅本机验证）

2026-12-11 · 按“后续 1”从 MuseScore_General 0.2.0 派生，用于验证冷首播能否由资产侧解决。

- 产物：`GM-lite-22k.sf2`，2,069,342 B，SHA-256 `d933e8b1f4bd0af91212ca1545ccc3304a30512f65f54f93da1379a9bc72697c`。129 个 preset（bank0 0–127 + bank128 program0）、11 个乐器、41 个 22.05 kHz mono 16-bit PCM 样本（PCM 约 2.0 MiB）。10 个代表乐器各取 3 个键样本：piano、chromatic、organ、guitar、bass、strings、brass、reed、flute、synth；鼓组 11 个样本覆盖键 35–81。衰减类（钢琴/马林巴/吉他）不循环，持续类优先保留源循环点，合成 lead 保留源短循环。
- 生成：从固定 SHA-256 的源 SF3 解码 Ogg，降采样、裁剪、混为 mono 后写 PCM SF2。两次独立生成哈希一致；INFO 内保留 `Derived from MuseScore_General 0.2.0 (MIT)` 说明。若采用，许可证包仍按 MIT + Sample Sources 处理，不得去掉来源声明。
- 本机结果（Realtek，`midi-probe bench long.mid`，多轮）：open 约 90–106 ms，file_first_pcm 约 90–106 ms，second_instance 4.0–6.2 ms；`bankcheck` 128/128 programs + 47/47 drum keys；`selftest` 通过。**冷首播首次满足 `<150 ms`**，资产侧不再是阻塞。
- 已知限制：GM-lite 只保留样本与循环，未保留源音量包络，note-off 释放很短；`pcmtest` 的 1 s 持续窗口在 GM-lite 下会静音（SF3 正常）。若采用 GM-lite，需要补 release 包络并重新定版；当前原型回归请用 SF3 跑 `pcmtest`。
- seek：90% 位置的未准备 seek 为 337–406 ms。已实现后台预渲染原型（见下），已准备 seek 降到 `<0.1 ms`，但未准备 far seek 仍受精确重放限制。
- 结论：GM-lite 只作为**替换候选**，不改变默认 `default.sf3` 和发布包；未做干净机/多端点验收，且严格 seek 门槛未过，MIDI 正式发行继续阻塞。若采用，需固定新哈希、更新许可证包、按验收清单重跑干净机，并单独解决 seek。

## seek 策略：后台预渲染（原型）

2026-12-11 · 按“后台预渲染”建议实现。

- 结构：`Prefetch` 在独立线程用独立 FluidSynth 实例从 frame 0 顺序渲染到线程安全的磁盘 PCM spool，每写完一块发布连续已准备前缀。`Playback` 优先读该前缀；seek 命中时只移动游标并读盘，未命中仍走现有精确重放，worker 继续推进。worker 不与音频线程共享 synth。`prefetch-test` 比较已准备 PCM 与连续渲染，样例一致，并覆盖超出有界前缀时的精确回退与读盘失败回退。
- 上限：spool 沿用 128 MiB 上限，约 5.8 分钟（48 kHz stereo F32）；更长的曲目只准备前缀，之后仍走精确重放。
- 成本：worker 与音频线程各自加载一次 bank；预渲染 spool 与 session spool 分离。产品接入时应避免同一段 PCM 写两份，并在 prefetch 可用时关闭 session spool 或共享存储。
- 取消：`Prefetch::stop()` 设置停止标志并 join；切歌应取消旧 worker。线程优先级/限速未在原型中实现。
- 本机结果（3 分钟 `long.mid`）：
  - GM-lite：预渲染完成 478–532 ms（10% 52–68 ms、50% 243–271 ms、90% 431–474 ms）；已准备 seek + 首块 0.008–0.041 ms；未准备 90% seek 367–377 ms。
  - 完整 SF3：预渲染完成 10.1 s（逐样本 Ogg 解码）；已准备 seek 0.008–0.034 ms；未准备 90% seek 3402 ms。
- 结论：
  - 已准备 seek 远低于 `<100 ms`；后台预渲染把“播放中/曲库预扫描后”的跳转变成 spool 读。
  - 严格“未准备 far seek `<100 ms`”仍未满足：目标超出已准备前缀时，精确状态必须从头重放，后台预渲染不能消除这段成本。若要求该门槛，需要分段/检查点状态重建，或规定预渲染完成后才允许 seek。
  - 预渲染本身有成本：GM-lite 约 0.5 s/3 min，完整 SF3 约 10 s/3 min；SF3 的逐样本 Ogg 解码使后台预渲染不适合作为默认主路径。若采用，优先使用 PCM 小音色（GM-lite）或在曲库扫描阶段完成。

## 后续

1. 延迟资产：已从 MIT 的 MuseScore_General 派生 GM-lite，本机冷首播达标；已实现后台预渲染原型，已准备 seek `<0.1 ms`，但严格未准备 far seek 仍未达标。下一步在“分段/检查点状态重建”和“预渲染完成后再允许 seek”之间定策，再在干净机复验两项门槛；Gervill 仅在权利链闭合并按 GPLv2 交付完整对应源码后才重新考虑。
2. 播放器接入：第一片已完成（见下节）；剩余设备/音色复用、后台预渲染或环形缓存、未准备 seek 门槛与按本决策打包。
   - 2026-12-14 补充：设置页新增实验性调音面板（16 族 × 11 参数 + A4/律制/总音量），由自研 `AlgoSynth` 生成试听 WAV，参数存 `playback.json`。
   - 2026-12-14 第二片：算法合成已接为**可切换的正式后端**，与 FluidSynth 共用 `IMidiRenderer` 接口；后端三态（自动/算法/音色库）持久化到 `playback.json` 的 `midi_backend`，默认自动——有完整运行时用 SF3，否则回退算法合成。算法后端无 DLL/SF3 加载，冷首播即时、任意方向 seek 只重放事件，绕开原延迟门槛与发行阻塞；FluidSynth 路径、默认音色 SHA-256 门槛与许可合规口径均保持不变。**这不改变本决策对音色库路径的验收结论**：若坚持用音色库作为唯一后端，两项延迟门槛与 CPack 打包仍未完成；算法后端作为默认回退时 MIDI 可正常发行，其听感 A/B 与产品侧延迟复测由用户验收后另行定策。
   - 2026-12-14 第三片（**发行决策**）：用户 A/B 试听后确认算法音色可接受，**算法合成升为默认后端**——`MidiConfig` / `PlaybackStore` / UI 默认值与缺键/越界钳制统一为算法合成；已有显式配置仍尊重不迁移。**发布包正式去音色库化**：CPack 明确不安装 `midi-runtime/`，包内只有 `music.exe` + 文档 + 许可证（34 成员 / 4,236,045 B）；音色库后端保留为可选（动态加载、不进导入表，用户自备运行时方可启用）。从正式 ZIP 解压到无运行时目录实测 `demo.mid` 播放/暂停/seek/自然结束全通过。据此**解除 MIDI 的发行阻塞**：默认路径不含 LGPL FluidSynth 与 SF3 资产，冷首播即时、任意 seek 只重放事件，原两项延迟门槛与 Gervill 权利链问题仅对「音色库作为唯一后端」成立，不再影响发布。本决策转为：默认算法合成路径放行；音色库路径维持原有验收门槛不变。

## 播放器接入（第一片，2026-12-11）

不改默认音色、不改发布门槛，先打通播放链路：

- `src/audio/MidiFile`：SMF 格式 0/1 解析（PPQN、tempo 表、EOT、轨道名），限制与原型一致（32 MiB、128 轨、100 万事件、4 小时）；只解析，不依赖音源。
- `src/library/MidiMetadata`：曲库扫描 `.mid/.midi` 时只解析文件，标题取轨道名，时长含 0.5 s 释放尾巴；扫描阶段不加载音色。
- `src/audio/MidiSynth`：`midi-runtime/libfluidsynth-3.dll` 经 `LoadLibrary` 加载，`music.exe` 导入表不变；`default.sf3` 加载前校验固定 SHA-256。缺 DLL/音色或校验失败只让 MIDI 播放报错，其它格式不受影响。
- `Decoder`：`open()` 只解析 SMF，`prepare()` 才加载运行时；`AudioEngine` 在锁外调用，交叉淡化/无缝预读的下一首同样先 `prepare()`。
- UI：文件对话框与拖入白名单加入 `.mid/.midi`；MIDI 不生成波形。
- 本机验证：`--midi-test`（解析/元数据/运行时渲染）、`--audio-test <mid>`（播放、暂停、seek、自然结束）、删除 `midi-runtime` 后 WAV 正常、`--library-test` 含 MIDI 的扫描/增量/JSON。

已知限制：未准备 seek 仍是精确重放（SF3 为秒级）；向后 seek 会重建 synth 并重读音色，且发生在引擎锁内；播放器尚未接入后台预渲染/环形缓存。两项延迟门槛与发行阻塞状态不变。
