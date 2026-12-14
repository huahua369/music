#pragma once

// 中英双语本地化。
//
// 设计：以「中文原文」作为翻译 key，英文译文存进 vgui context 的 "en" 表。
// - 中文模式：把 context 语言设为空串（""），vgui_translate 直接返回 key，
//   即界面上的中文原文，无需为 zh 单建一张表。
// - 英文模式：语言设为 "en"，vgui_translate 查 en 表返回译文；未登记的
//   key 回退成中文原文，所以即便漏翻一条也不会破版或显示空串。
//
// 之所以直接复用 vgui 的字符串表：vgui_context_set_language() 会自动重刷
// 所有绑定了 text_key 的控件（vgui_i18n_refresh），配合本项目既有的
// rebuild_ui（主题切换在用）即可做到「即时切换 + 保留队列/播放位置/滚动」。

#include <string>

struct vgui_context;

namespace music::i18n {

// 支持的语言。字段值直接作为 vgui 语言码写入 playback.json。
enum class Language {
	Chinese = 0,   // zh——界面显示中文原文（key）
	English = 1,   // en——查 en 表显示译文
};

// 字符串 ↔ 枚举。未知/缺键一律 Chinese。
Language language_from_string(const std::string& s);
const char* language_code(Language lang);

// 当前语言（进程全局，启动时由 playback.json 恢复）。
Language current();
// 仅更新全局状态，不触碰 vgui context。
void set_current(Language lang);

// 把全部英文译文注册进 context 的 "en" 表；重复调用安全（幂等）。
// 必须在 vgui_create() 之后、build_layout() 之前调用一次。
void install(vgui_context* ctx);

// 把 context 语言切换为 lang；会触发 vgui 自动重刷已绑定 text_key 的控件。
void apply(vgui_context* ctx, Language lang);

// 翻译单个 key：中文模式返回中文原文，英文模式返回译文（未命中回退中文）。
// ctx 为空时返回 key 本身。返回值指向 context 内部稳定存储，勿长期持有。
const char* tr(vgui_context* ctx, const char* key);

// 模板化翻译：先翻译 fmt，再用 args 做 printf 替换。用于「共 N 首」这类
// 中英文语序不同的动态文本；fmt 中的 %d/%s/%f 等在两种语言里保持一致。
std::string trf(vgui_context* ctx, const char* fmt, ...);

// 全局 context 版：install() 时记住 ctx，供 UI 各处（尤其字符串拼接）
// 在不方便取 context 时调用。UI 全在主线程，安全。
void set_global_context(vgui_context* ctx);
const char* tg(const char* key);
std::string tgf(const char* fmt, ...);

// 统计：en 表登记的 key 数，供冒烟测试断言翻译表已加载。
std::size_t entry_count();

} // namespace music::i18n
