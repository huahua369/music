# MIDI 默认音色与发布合规（历史记录，已废弃）

2026-12-11 起这里记录过 SF3 / FluidSynth / Gervill / GM-lite 与后台预渲染的评估和默认音色决策。2026-12-14 用户在 A/B 试听后确认自研算法音色可接受，最终决定**整体移除音色库路径**，本文件只保留历史索引，不再作为现行规范。

## 最终状态（2026-12-14）

- MIDI 固定走自研算法合成：`AlgoMidiRenderer` 是唯一实现，`MidiBackend.h` 只保留 `IMidiRenderer` 与 `MidiConfig { tuning }`；没有 FluidSynth、SoundFont、动态加载或 `midi-runtime/`。
- 音色库实现文件 `src/audio/MidiSynth.{h,cpp}` 与整套 `tools/midi-prototype/` 已删除；旧 `playback.json` 中的 `midi_backend` 键读取时忽略、保存时移除。
- 发布包只有 `music.exe` + 文档 + 许可证。原 SF3 SHA-256、FluidSynth/libsndfile LGPL、Gervill 权利链、冷首播与未准备 seek 门槛都只针对已移除的历史路径，不再影响发行。
- 现行说明见 [README.md](../../README.md) 的 MIDI 章节与 [播放器方案](../player-plan.md) §5.3.1。

## 历史索引

- 2026-12-11：曾把 MuseScore_General 0.2.0 SF3 定为默认音色，并要求加载前校验固定 SHA-256；Gervill 固定 SF2 因权利链未闭合不随包。
- 2026-12-11：实测该路径未满足未准备冷首播 `<150 ms` 与未准备 seek `<100 ms` 门槛，MIDI 一度阻塞发行；GM-lite 小音色与后台预渲染只作为本机候选。
- 2026-12-14：调音面板与自研算法合成落地；随后接入正式播放并与音色库 A/B 渲染对比。用户接受算法音色后，默认后端切换为算法合成，最终移除音色库代码与原型工具，发行阻塞解除。
