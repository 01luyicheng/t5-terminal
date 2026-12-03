/**
 * @file ui_ime.h
 * @brief 云输入法候选栏 UI（G3）：挂在键盘上方，9 候选横排 + 翻页箭头 + partial 提示
 *
 * 线程模型：
 *   - 所有 UI 操作（create/show/hide/set_cands/set_partial/reset）均在 LVGL 线程调用。
 *   - 候选数据由 ui_kbd 的 IME 轮询逻辑（LVGL timer 内 gw_status + gw_ime_cands）取到后，
 *     调用 ui_ime_set_cands 写入。无跨线程访问。
 *
 * 降级取舍（硬要求 §7）：IME 失败 1 次 → 本会话自动直通英文（ui_kbd 层控制），
 *   候选栏隐藏且不再触发查询；恢复由 gw_available() 重新可用或用户重开 IME 触发。
 *
 * 内存（硬约束 §6）：候选 9×16B（GW_IME_WORD_MAX）、partial 64B（GW_IME_PARTIAL_MAX），
 *   均在模块内静态缓冲，无动态分配。
 */
#ifndef __UI_IME_H__
#define __UI_IME_H__

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 候选栏高度（px）：9 个 16px 汉字 + 两侧留白，紧凑但不局促 */
#define UI_IME_BAR_H 28
/* 每页候选数（与服务端 GW_IME_CAND_MAX 对齐） */
#define UI_IME_CAND_MAX 9
/* partial 提示串上限（服务端 GW_IME_PARTIAL_MAX，留余量） */
#define UI_IME_PARTIAL_MAX 64

/**
 * @brief 创建候选栏，挂到 parent（通常是键盘 s_kbd 容器，作为第一个子对象即键盘顶部）。
 *        创建后默认隐藏，需 show() 才显示。
 */
void ui_ime_create(lv_obj_t *parent);

/**
 * @brief 销毁候选栏：删除 s_bar 并把 s_bar/s_btns[]/s_partial_lbl 全部置 NULL。
 *        键盘重建（ui_kbd rebuild_async）与键盘销毁的唯一拆解点；幂等。
 *        调用后 show/hide/set_cands/set_partial/reset 均安全 no-op。
 */
void ui_ime_destroy(void);

/** 显示候选栏（滑入/直接显示，随键盘显隐动画同步） */
void ui_ime_show(void);
/** 隐藏候选栏 */
void ui_ime_hide(void);
/** 查询当前是否可见 */
bool ui_ime_is_visible(void);

/**
 * @brief 写入候选词数组并刷新 UI（最多 n 项，每项 ≤GW_IME_WORD_MAX）。
 *        n==0 时清空候选显示（候选栏仍可见，显示 partial 提示）。
 *        调用方负责在 LVGL 线程执行。
 */
void ui_ime_set_cands(const char cands[][16], int n);

/**
 * @brief 设置 partial 提示（剩余拼音，候选栏右侧小字显示，如"ni hao"）。
 *        partial 为 NULL 或空串时清除提示。
 */
void ui_ime_set_partial(const char *partial);

/**
 * @brief 复位：清空候选 + partial + 隐藏。上屏/取消/降级时调用。
 */
void ui_ime_reset(void);

#ifdef __cplusplus
}
#endif

#endif /* __UI_IME_H__ */
