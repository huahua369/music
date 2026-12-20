# Vulkan / VSYNC：单在途帧试用

日期：2026-12-04。用户决定：只在 Vulkan / VSYNC 提供可回退的 1 帧试用，默认仍为 2 帧。依据本机逐字歌词验收与流畅度对照：缩短了松手以后到画面出现的时间，正常窗口中频谱和自动滚动仍约 60 Hz。结果未涵盖其他设备或高负载，不改全局默认。

## 决定

- 设置 → 外观加入 **降低界面延迟（1 帧在途，试用）**。开关表示保存的偏好，旁边说明本次运行状态；开启、关闭均在下次启动时生效。它是 SDL GPU 设备的在途帧上限，不是刷新率上限、绝对的交换链图像数或音频缓冲。实际驱动必须是 `vulkan`，并且主窗口的创建策略明确选择 VSYNC；不自动改变渲染后端或呈现模式。其它配置不能开启，但如已有保存的开启偏好仍可关闭。
- 复用 `PlaybackStore` 的顶层可选 JSON 布尔值 `gpu_single_frame_trial`，不提高 schema 版本。只有完整可读的主文件、当前整数 schema 版本和明确 `true` 才能授权试用；缺键、非布尔、读取失败、未知 schema 及从 `.bak` 恢复均视为关闭。旧备份继续恢复歌单和会话，但不能撤销一次成功的关闭。保存未确认时撤销内存中的开关变化，按现有方式延迟重建界面并提示；原子替换失败时不删除主文件，不把可能过期的备份提升为新的主文件。
- 设备创建、读取偏好之后，首个窗口 claim 之前才可调用 `SDL_SetGPUAllowedFramesInFlight(device, 1)`；默认、无资格和临时回退均不调用此 API。共享 `kMainWindowVsync` 决定试用资格和 vgui 的建窗参数；在固定 SDL 中成功 claim 的交换链默认就是 SDR/VSYNC。固定 Vulkan 源码在没有已 claim 窗口时只记录在途帧数，不重建交换链。遇到设置失败记日志并走默认；以主窗口真实绘制验收，不以配置读出或启动日志作为可见性证据。
- 不能进入设置时，先退出播放器，再仅给下一个进程设 `MUSIC_GPU_DEFAULT_FRAMES=1`。它绕过本次试用，但不修改偏好；在安全启动中关闭开关后，之后可正常启动、保持 2 帧。选择此方案是为了避免编辑、删除或回滚整个播放数据文件，也不影响旧实例或其他程序。

## 理由与复核

- 核对 2026-12-04 的 [SDL GPU 在途帧契约](https://wiki.libsdl.org/SDL3/SDL_SetGPUAllowedFramesInFlight)、[窗口认领的默认呈现模式](https://wiki.libsdl.org/SDL3/SDL_ClaimWindowForGPUDevice)、安装头及 [SDL 3.4.14 Vulkan 实现](https://raw.githubusercontent.com/libsdl-org/SDL/release-3.4.14/src/gpu/vulkan/SDL_gpu_vulkan.c)。不热切换：SDL 对已 claim 窗口重建交换链，可能阻塞且影响多窗口。依赖固定 vgui `edf6c03d`，不新增库；[nlohmann/json 3.12.0 的布尔读入](https://raw.githubusercontent.com/nlohmann/json/v3.12.0/include/nlohmann/detail/conversions/from_json.hpp)拒绝字符串、数字和 `null` 的隐式转换，复用现有带默认值读取。
- 设计复核：采纳主文件单独授权、无资格状态的回调门控、保存失败只报未确认、验证真实首屏和条件分支。现有 vgui 主窗建窗没传播 SDL claim 错误，且重复设置同值 VSYNC 可能重建已存在的交换链；这是 [vgui 后端](../../third_party/vgui/backends/vgui_sdl3.cpp) 的独立生命周期问题。试用设置在 claim 之前，不新增已认领窗口的重建，也不接管 vgui 的所有权；用可见窗口验收，并提供不依赖窗口的安全回退。本播放器改动不修改有独立工作流的 vgui 子模块。
- 实现复核：完整读取 JSON 对象之后的剩余字节，拒绝尾随垃圾及 NUL；按原始整数值授权，避免隐式转换。继续使用同目录 `std::filesystem::rename` 作原子替换；失败只清理临时文件，防止过期的「开启」备份被复制回主文件。Windows 测试锁定旧备份和临时文件，覆盖这条错误路径。

## 验收

1. x64/x86 Release 构建；旧文件（缺键）、合法值、错类型、主文件损坏而备份有旧的开启偏好由自测覆盖。
2. 同一隔离便携会话：切换后本次实际状态不变；重启开启为 1，关闭重启为 2；安全启动为 2 且不擦除偏好，之后可正常启动或从该会话关闭。试用和回退均确认首屏能绘制；保存失败开关复位且无错误的成功提示。
3. 非 Vulkan、非固定 VSYNC 路径不调用单帧设置；无资格仍能关闭已有偏好。完成设置页和歌词、波形、频谱、播放切换自测回归。

## 本机验收记录

- x64 / x86 Release 均构建通过；两架构 `--store-test`、`--lyrics-test`、`--waveform-test`、`--spectrum-test`、`--crossfade-test`、`--gapless-test` 通过。存储自测覆盖关闭后的过期备份、错误 schema / 字段类型、尾随坏字节，以及锁定临时文件导致原子替换失败。
- x64 隔离便携窗口按 2 → 安全 2（保持已保存偏好）→ 正常启用 1 → 关闭后 2 跑通，并验证可从安全启动直接关闭。实测进入设置、调整窗口大小后正常绘制；临时文件位置不可写时，开关复位并提示保存未确认。启用 1 后，两种歌词窗口实测正常逐字染色、倒跳、词间停顿与坏 KRC 回退。
- 仅改变 VSYNC 策略的隔离制品在 Vulkan MAILBOX 真实绘制，偏好为真但未应用。Direct3D12 在本机的现有 vgui 初始化阶段不可用，未完成真实非 Vulkan 窗口验收；对实际资格判断的受控测试确认非 Vulkan 不调用 setter，默认、恢复和 setter 失败均进入相应分支。2026-12-20 用户确认手工验收通过（见 `../player-plan.md` §8.3）。未更改子模块或系统设置。
- 复核发现的「恢复后保存可能覆盖唯一有效备份」已在[播放数据备份轮换](playback-backup-rotation.md)单独处理；试用授权规则不变。
