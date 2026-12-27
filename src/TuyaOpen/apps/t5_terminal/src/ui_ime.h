/**
 * @file ui_ime.h
 * @brief 云输入法候选栏 UI（G3）：挂在键盘顶部，候选横排 + 最右“下页”+ partial/提示
 *
 * 几何：候选栏高 UI_IME_BAR_H=32px，作为键盘 s_kbd 内绝对定位的顶条；键帽区
 * 在它下方（键盘总高 216+32=248，键帽绝对位置不变）。仅中文输入激活时显示，
 * 关闭时键盘仍 320x216，各页让位与改造前一致。
 *
 * 线程模型：
 *   - 所有 UI 操作（create/show/hide/set_cands/set_partial/set_more/reset）均在
 *     LVGL 线程调用。候选数据由 ui_kbd 的 IME 轮询逻辑取到后调用 set_cands。
 *   - 无跨线程访问。
 *
 * 内存：候选 9×64B（GW_IME_WORD_MAX）、partial 64B，均在模块内静态缓冲，无动态分配。
 */
#ifndef __UI_IME_H__
#define __UI_IME_H__

#include "lvgl.h"
#include "gateway_client.h" /* GW_IME_CAND_MAX / GW_IME_WORD_MAX 容量对齐 */

#ifdef __cplusplus
extern "C" {
#endif

/* 候选栏高度（px）：候选/下页钮高 28 + 上下各 2 留白 */
#define UI_IME_BAR_H 32
/* 每页候选数（与服务端 GW_IME_CAND_MAX 对齐） */
#define UI_IME_CAND_MAX GW_IME_CAND_MAX
/* 每候选 UTF-8 字节上限（含 NUL） */
#define UI_IME_WORD_MAX GW_IME_WORD_MAX
/* partial/提示串上限（服务端 GW_IME_PARTIAL_MAX，留余量） */
#define UI_IME_PARTIAL_MAX 64

/**
 * @brief 创建候选栏，挂到 parent（键盘 s_kbd 容器），绝对定位在顶部 y=0。
 *        创建后默认隐藏，需 show() 才显示。
 */
void ui_ime_create(lv_obj_t *parent);

/**
 * @brief 销毁候选栏：删除 s_bar 并把 s_bar/s_btns[]/s_partial_lbl 全部置 NULL。
 *        键盘重建（ui_kbd rebuild_async）与键盘销毁的唯一拆解点；幂等。
 */
void ui_ime_destroy(void);

/** 显示候选栏（随键盘显隐同步） */
void ui_ime_show(void);
/** 隐藏候选栏 */
void ui_ime_hide(void);
/** 查询当前是否可见 */
bool ui_ime_is_visible(void);

/**
 * @brief 写入候选词数组并刷新 UI（最多 n 项，每项 ≤UI_IME_WORD_MAX）。
 *        按候选文字实际像素宽 + 可用宽计算能显示几个（ime_bar_fit），放得下
 *        几个显示几个；n==0 时清空候选，改显示 partial 提示。
 *        调用方负责在 LVGL 线程执行。
 */
void ui_ime_set_cands(const char cands[][UI_IME_WORD_MAX], int n);

/**
 * @brief 设置 partial 提示（无候选时显示已输入拼音/剩余拼音；也用于 fatal 文案）。
 *        partial 为 NULL 或空串时清除提示。
 */
void ui_ime_set_partial(const char *partial);

/** 设置是否还有下一页（最右“下页”钮可点性/样式） */
void ui_ime_set_more(bool more);

/**
 * @brief 复位：清空候选 + partial + more + 隐藏。上屏/取消/降级时调用。
 */
void ui_ime_reset(void);

#ifdef __cplusplus
}
#endif

#endif /* __UI_IME_H__ */
