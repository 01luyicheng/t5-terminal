/**
 * @file ui_ime.c
 * @brief 云输入法候选栏 UI 实现（G3）：9 候选横排 + partial 提示，挂键盘上方
 *
 * 线程模型：全部操作在 LVGL 线程执行（ui_kbd 的 timer 轮询内调用 set_cands/set_partial）。
 * 无跨线程访问；候选数据来自 gw_ime_cands 快照拷贝（互斥保护在 gateway_client 内）。
 *
 * 降级取舍：本模块只做展示，不参与降级判定。降级逻辑在 ui_kbd 层：
 *   IME 失败 1 次 → 不再触发查询 + 调 ui_ime_reset() 隐藏；恢复由 gw_available() 或用户重开。
 */
#include "ui_ime.h"
#include "ui_theme.h"
#include "ui_font.h"
#include "ui_ds.h" /* ui_ds_text_ok 字表纪律 */
#include <stdio.h>
#include <string.h>

/* 候选栏容器（挂 s_kbd 第一个子对象，即键盘顶部） */
static lv_obj_t *s_bar = NULL;
/* 9 个候选按钮（flex 横排，flex_grow=1 等分宽度） */
static lv_obj_t *s_btns[UI_IME_CAND_MAX];
/* partial 提示 label（候选栏右侧，显示剩余拼音如"ni hao"） */
static lv_obj_t *s_partial_lbl = NULL;

/* ---------- 候选按钮回调 ---------- */

static void cand_cb(lv_event_t *e)
{
    lv_obj_t *btn = (lv_obj_t *)lv_event_get_target(e);
    int idx = (int)(intptr_t)lv_obj_get_user_data(btn);

    /* 委托给 ui_kbd 处理上屏（避免 ui_ime 依赖 ui_kbd 反向头） */
    extern void ui_ime_cand_pick(int idx);

    ui_ime_cand_pick(idx);
}

/* ---------- 对外接口 ---------- */

void ui_ime_create(lv_obj_t *parent)
{
    if (NULL == parent) {
        return;
    }
    if (NULL != s_bar) {
        return; /* 已存在：生命周期唯一入口是 ui_kbd 重建路径，不重复建 */
    }
    /* 候选栏容器：绝对定位在键盘容器内顶部（y=0），高度 28px，
     * flex_column 布局下作为第一个子对象即排在键盘内容上方 */
    s_bar = lv_obj_create(parent);
    lv_obj_remove_style_all(s_bar);
    lv_obj_set_size(s_bar, 320, UI_IME_BAR_H);
    lv_obj_set_pos(s_bar, 0, 0);
    lv_obj_set_style_bg_color(s_bar, lv_color_hex(UI_COL_KBD_BG), 0);
    lv_obj_set_style_bg_opa(s_bar, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(s_bar, 2, 0);
    lv_obj_set_style_pad_column(s_bar, 2, 0);
    lv_obj_set_flex_flow(s_bar, LV_FLEX_FLOW_ROW);
    lv_obj_remove_flag(s_bar, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_bar, LV_OBJ_FLAG_HIDDEN);

    /* 9 个候选按钮：flex_grow=1 等分宽度（每个约 32px 宽），文字截断用 DOT */
    for (int i = 0; i < UI_IME_CAND_MAX; i++) {
        lv_obj_t *btn = lv_button_create(s_bar);

        lv_obj_set_height(btn, UI_IME_BAR_H - 4);
        lv_obj_set_width(btn, 0);
        lv_obj_set_flex_grow(btn, 1);
        lv_obj_set_style_pad_all(btn, 0, 0);
        lv_obj_set_style_radius(btn, 4, 0);
        lv_obj_set_style_bg_color(btn, lv_color_hex(UI_COL_KBD_KEY), 0);
        lv_obj_set_style_bg_color(btn, lv_color_hex(UI_COL_PRESSED), LV_STATE_PRESSED);
        lv_obj_set_style_text_color(btn, lv_color_hex(UI_COL_TEXT_HI), 0);
        lv_obj_set_style_border_width(btn, 0, 0);
        lv_obj_set_style_shadow_width(btn, 0, 0);
        lv_obj_set_style_text_font(btn, &lv_font_cjk_16, 0);

        lv_obj_t *lbl = lv_label_create(btn);

        lv_label_set_text(lbl, "");
        lv_obj_set_style_text_font(lbl, &lv_font_cjk_16, 0);
        lv_obj_center(lbl);

        lv_obj_set_user_data(btn, (void *)(intptr_t)i);
        lv_obj_add_event_cb(btn, cand_cb, LV_EVENT_CLICKED, NULL);
        lv_obj_add_flag(btn, LV_OBJ_FLAG_HIDDEN); /* 初始隐藏，有候选才显示 */

        s_btns[i] = btn;
    }

    /* partial 提示 label（候选栏右侧，显示剩余拼音） */
    s_partial_lbl = lv_label_create(s_bar);

    lv_label_set_text(s_partial_lbl, "");
    lv_obj_set_style_text_font(s_partial_lbl, &lv_font_cjk_16, 0);
    lv_obj_set_style_text_color(s_partial_lbl, lv_color_hex(UI_COL_TEXT_LO), 0);
    lv_obj_set_flex_grow(s_partial_lbl, 0);
}

void ui_ime_destroy(void)
{
    /* 键盘重建/销毁的统一拆解路径（P0 键盘 UAF 根因）：候选栏对象在这里
     * 唯一一处删除，随后把 s_bar/s_btns/s_partial_lbl 全部置 NULL。
     * 之后任何 ui_ime_* 调用都只看到 NULL，绝不会写已释放的 lv_obj_t。 */
    if (NULL != s_bar) {
        lv_obj_delete(s_bar); /* 子件（9 候选钮 + partial label）随候选栏回收 */
        s_bar = NULL;
    }
    for (int i = 0; i < UI_IME_CAND_MAX; i++) {
        s_btns[i] = NULL;
    }
    s_partial_lbl = NULL;
}

void ui_ime_show(void)
{
    if (NULL != s_bar) {
        lv_obj_clear_flag(s_bar, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(s_bar);
    }
}

void ui_ime_hide(void)
{
    if (NULL != s_bar) {
        lv_obj_add_flag(s_bar, LV_OBJ_FLAG_HIDDEN);
    }
}

bool ui_ime_is_visible(void)
{
    if (NULL == s_bar) {
        return false;
    }
    return !lv_obj_has_flag(s_bar, LV_OBJ_FLAG_HIDDEN);
}

void ui_ime_set_cands(const char cands[][16], int n)
{
    int count = (n > UI_IME_CAND_MAX) ? UI_IME_CAND_MAX : n;

    /* 候选栏已被销毁（悬垂防御）：直接返回，不得解引用 s_btns[] */
    if (NULL == s_bar) {
        return;
    }
    if (count < 0) {
        count = 0;
    }
    for (int i = 0; i < UI_IME_CAND_MAX; i++) {
        lv_obj_t *btn = s_btns[i];
        lv_obj_t *lbl = (NULL != btn) ? lv_obj_get_child(btn, 0) : NULL;

        if (NULL == btn || NULL == lbl) {
            continue; /* 单个候选钮失效（重建竞态）：跳过，不写悬垂对象 */
        }
        if (i < count && NULL != cands && '\0' != cands[i][0]) {
            lv_label_set_text(lbl, cands[i]);
            lv_obj_clear_flag(btn, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_label_set_text(lbl, "");
            lv_obj_add_flag(btn, LV_OBJ_FLAG_HIDDEN);
        }
    }
    /* 有候选时确保候选栏可见（调用方决定 show/hide，此处只刷新内容） */
}

void ui_ime_set_partial(const char *partial)
{
    if (NULL == s_partial_lbl) {
        return;
    }
    if (NULL == partial || '\0' == partial[0]) {
        lv_label_set_text(s_partial_lbl, "");
    } else {
        char buf[UI_IME_PARTIAL_MAX];

        snprintf(buf, sizeof(buf), "%s", partial);
        lv_label_set_text(s_partial_lbl, buf);
        (void)ui_ds_text_ok(buf);
    }
}

void ui_ime_reset(void)
{
    for (int i = 0; i < UI_IME_CAND_MAX; i++) {
        if (NULL != s_btns[i]) {
            lv_obj_add_flag(s_btns[i], LV_OBJ_FLAG_HIDDEN);
        }
    }
    ui_ime_set_partial(NULL);
    ui_ime_hide();
}
