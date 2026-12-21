# 第三方许可证与发布合规

本文回答一个具体问题：**把 `music.exe` 打包发出去（静态链接了 TagLib 等库）合不合法、需要做什么**。

结论先写在这里：

1. **可以发布**，前提是按 **MPL-1.1** 分支使用 TagLib —— TagLib 是 `LGPL-2.1-only OR MPL-1.1` 双许可，选 MPL 分支就不受 LGPL「必须让用户能替换库」的约束。
2. 发布包必须附带各库的许可证全文（含 TagLib 的 MPL 文本），并注明 FreeType 版权声明（FTL 的强制要求）。
3. 如果将来改选 LGPL-2.1 分支，或把 TagLib 改成动态链接，处理方式在 §5。

## 1. 静态链接的实证

`music.exe` 的导入表里只有系统 DLL，所有第三方库都是**静态链接进 exe**：

```
KERNEL32.dll  USER32.dll  GDI32.dll  WINMM.dll  IMM32.dll  ole32.dll
OLEAUT32.dll  VERSION.dll  ADVAPI32.dll  SETUPAPI.dll  SHELL32.dll
```

复核命令：

```bash
dumpbin -nologo -dependents out/bin/x64d/music.exe
```

（`dumpbin` 在 `VC/Tools/MSVC/<ver>/bin/Hostx64/x64/` 下。若哪天出现 `SDL3.dll` / `tag.dll` 之类的非系统项，说明某个库退回动态链接，§5 的第二条就要执行。）

> MIDI 走自研算法合成，零运行时依赖，发布包维持纯单 exe（仅系统 DLL）。音色库实现已从代码与原型工具中移除，不存在第三方 MIDI DLL、`LoadLibrary` 或音色文件（见 §9）。

## 2. 依赖与许可证

版本取自 `vcpkg.json` 与 `out/vcpkg_installed/x64-windows-static/share/*/vcpkg.spdx.json`。

| 组件 | 版本 | SPDX 许可 | 合规要点 |
| --- | --- | --- | --- |
| **TagLib** | 2.0（`overrides` 锁定） | `LGPL-2.1-only OR MPL-1.1` | 双许可；**本项目按 MPL-1.1 使用**，见 §3 |
| **FreeType** | 2.14.3 | `FTL OR GPL-2.0-or-later` | 双许可；**必须按 FTL 使用**，并在文档中致谢，见 §4 |
| SDL3 | 3.4.14 | `Zlib AND MIT AND Apache-2.0 AND BSD-3-Clause` | 保留版权与许可文本 |
| vgui | 子模块（MIT） | MIT | 本项目自有代码 |
| libovg | 子模块（MIT） | MIT | 同上 |
| opusfile | 0.12 | BSD-3-Clause | 保留版权声明 |
| libopus / libogg | 1.6.1 / 1.3.6 | BSD-3-Clause | 同上 |
| nlohmann-json | MIT | MIT | header-only |
| dr_libs | — | `Unlicense OR MIT-0` | 无实际义务 |
| stb | — | `MIT OR CC-PDDC` | 无实际义务 |
| HarfBuzz | 14.3.1 | `MIT-Modern-Variant AND MIT` | 保留声明 |
| Fontconfig | 2.17.1 | MIT | 保留声明 |
| ICU | 78.3 | ICU | 附 ICU 许可与 Unicode 数据条款 |
| Vulkan-Headers / Loader / VMA | 1.4.357 / 3.4.0 | `Apache-2.0 OR MIT` / MIT | 保留声明；运行期由驱动提供 |
| glslang | 16.4.0 | BSD-3-Clause / Apache-2.0 | 保留声明 |
| zlib / libpng / expat / brotli / bzip2 | 1.3.2 / 1.6.58 / 2.8.3 / 1.2.0 / 1.0.8 | `Zlib` / `libpng-2.0` / `MIT` / `MIT` / `bzip2-1.0.6` | 保留声明 |
| glm / entt / Clipper2 / utfcpp / dirent | 1.0.3 / 3.16.0 / 2.0.1 / 4.1.1 / 1.26 | `MIT` / `MIT` / `BSL-1.0` / `BSL-1.0` / `MIT` | 保留声明 |

没有 GPL / AGPL 组件被静态链接（FreeType 的 GPL 分支不选即可，见 §4）。

## 3. TagLib：为什么按 MPL-1.1 用

TagLib 的 `COPYING` 是 LGPL-2.1 全文，`COPYING.MPL` 是 MPL-1.1 全文，两者是**并列可选**的双许可，不是「二者叠加」。两条路径对静态链接的后果完全不同：

| | LGPL-2.1（§6） | MPL-1.1（§3） |
| --- | --- | --- |
| 静态链接进闭源 exe | 允许，但必须让用户能把**修改后的库**重新链接进程序 | 允许，无重新链接要求 |
| 具体义务 | 随包提供完整对应源码，**或**提供可重链接的目标文件（`.obj`），**或**改成动态链接 | 保留版权与许可声明；告知如何获取源码；**修改过 TagLib 源文件**才需公开那些文件 |
| 对本项目 | 需要额外产出 `tag.lib` + 链接脚本，麻烦 | 只需附 MPL 文本 + 源码出处 |

本项目**不修改 TagLib 源码**，因此 MPL-1.1 路径下义务最小，选择它。

落地要求：

- 发布包附 `taglib-MPL-1.1.txt`（由 §6 的脚本收集）。
- 在发布说明里写明 TagLib 的版本与获取地址（<https://taglib.org/>，本机由 vcpkg `overrides` 固定在 2.0）。
- 一旦有人改动 `out/vcpkg_installed/.../taglib` 的源码，就必须把那部分修改以 MPL-1.1 公开。

## 4. FreeType：必须明确选 FTL

FreeType 是 `FTL OR GPL-2.0-or-later`。**若被认定为按 GPL 分支使用，整个静态链接的 exe 都要按 GPL 开源** —— 这是这份清单里唯一有传染风险的项。

FTL 的义务很轻，但有两条硬性的：

1. 在程序文档（关于/致谢）里写明：
   > Portions of this software are copyright © The FreeType Project (<https://www.freetype.org/>). All rights reserved.
2. 不得把 FreeType 说成是自己的产品，也不得去掉版权声明。

FreeType 是被 Fontconfig / HarfBuzz 拉进来的传递依赖（vgui 的文字渲染需要它），不是直接依赖，但**确实静态链接进了 exe**，所以要按上面办。

## 5. 换路径的两种做法

**A. 坚持 LGPL-2.1 分支（不推荐）**
需要随二进制提供可重新链接的材料：把 TagLib 的 `.obj`/`.lib` 与链接命令一起打包，或提供书面承诺。工作量明显更大。

**B. 改成动态链接 TagLib（推荐给闭源分发）**
用 `x64-windows`（动态）triplet 装 TagLib，发布包里带 `tag.dll`，并在 `LICENSES/` 里附 LGPL 文本与「可替换 DLL」说明。代价是分发物从单文件变成 exe + dll。

当前选择：**静态链接 + MPL-1.1**，发布物保持单 exe。

## 6. 生成许可证包

```bash
bash tools/collect-licenses.sh
```

产物（`dist/` 已被 `.gitignore` 忽略，属于发布产物而非源码）：

```
dist/LICENSES/                 # 30 个许可证全文，一个包一个文件
dist/LICENSES-MANIFEST.txt     # 清单与生成时间
```

脚本做三件事：从 `out/vcpkg_installed/x64-windows-static/share/*/copyright` 收集每个包的许可文本；补上 TagLib 的 `COPYING.MPL`（它的 `copyright` 里只有 LGPL 全文）；拷入项目自身的 `LICENSE.txt`。

发布时把 `dist/LICENSES/` 与 exe 一起打包，或者把这段文本合并进「关于」页。

## 7. 发布前检查清单

- [x] `dumpbin -dependents` 确认没有新增非系统 DLL（若有，跑 §5 B）（2026-12-21 对 Release exe 核对：仅系统 DLL，第三方库全部静态链接）
- [x] `bash tools/collect-licenses.sh` 重新生成，确认 `taglib-MPL-1.1.txt` 与 `freetype.txt` 都在（2026-12-21 重新生成 30 份并核对，随 ZIP/NSIS 发布包分发）
- [x] 「关于」或 README 里写上 §4 的 FreeType 致谢原文（已写入设置页「关于」卡片，2026-12-20）
- [x] 注明 TagLib 版本与源码地址（MPL 的源码可得性要求；README 依赖说明与本文 §3 已注明版本 2.0 与 https://taglib.org/）
- [x] 确认没有改动过 TagLib 源码；如有，公开那部分修改（本仓无 TagLib 源码补丁，`vcpkg.json` 的 overrides 仅锁定版本 2.0，2026-12-20 核对）
- [x] MIDI：算法合成是唯一实现，发布 ZIP 不含任何 MIDI 运行时、音色库、探针 EXE、测试夹具或本地 install 树（CPack 已固化）
- [x] MIDI：无外部运行时时 MIDI 仍可播（从正式 ZIP 解压实测 `--audio-test demo.mid` 通过）；不存在错架构 DLL 问题
- [x] 填好项目自身的 `LICENSE.txt`（已署名 `Copyright (c) 2026 hua`）

## 8. 已知缺口

- 无。三份自有 LICENSE（主仓库、vgui、ovg）均已署名 `Copyright (c) 2026 hua`。
- vcpkg 的 `share/<pkg>/vcpkg.spdx.json` 里 `licenseDeclared` 全是 `NOASSERTION`，本文的许可字段取自各 port 的 `vcpkg.json`，属于上游声明而非法律审查。
- MIDI 固定走自研算法合成，代码与发布包都不含第三方音色库资产或运行时，**不阻塞发行**；历史音色库路径已整体移除，见 §9 与 [MIDI 默认音色与发布合规（历史）](decisions/midi-default-bank.md)。
- 本机 `vulkan-loader`、`glslang`、`pkgconf` 的 port 未填 `license` 字段，表中按上游仓库的公开许可（Apache-2.0 / BSD-3-Clause / ISC）登记，正式对外发布前建议再核对一遍对应版本的 `COPYING`。

## 9. MIDI 运行时（已移除）

MIDI 固定由自研算法合成渲染，代码中不再有 FluidSynth、SoundFont、`LoadLibrary` 或 `midi-runtime/` 路径，原型工具也已删除。因此本节没有需要随包分发的第三方 MIDI 资产，也不存在可选运行时、错架构 DLL、SF3 SHA-256、Gervill 权利链或 LGPL 可替换 DLL 义务。历史评估见 [MIDI 默认音色与发布合规（历史）](decisions/midi-default-bank.md)；`dumpbin -dependents` 仍应只有系统 DLL。
