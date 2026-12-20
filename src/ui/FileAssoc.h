#pragma once

namespace music::ui {

// 当前用户（HKCU）音频文件关联：ProgID "music.audio" + 受支持扩展名。
// 启用后双击音频文件经单实例转交打开；禁用只删除指向本播放器的值。
bool file_association_enabled();
bool set_file_association(bool on);

} // namespace music::ui
