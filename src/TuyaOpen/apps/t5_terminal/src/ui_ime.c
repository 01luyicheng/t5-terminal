/**
 * @file ui_ime.c
 * @brief 云输入法候选栏 UI 实现（G3）：候选横排（放得下几个显示几个）+ 下页 + partial
 *
 * 线程模型：全部操作在 LVGL 线程执行（ui_kbd 的 200ms 轮询内调用 set_cands/set_partial）。
 * 无跨线程访问；候选数据来自 gw_ime_cands 快照拷贝（互斥保护在 gateway_client 内）。
 *
 * 降级/退避由 ui_kbd 层统一判定；本模块只做展示。fatal 时 ui_kbd 通过
 * ui_ime_set_partial() 在候选栏内显示一次提示文案。
 */
#include "ui_ime.h"
#include "ui_theme.h"
#include "ui_font.h"
#include "ui_ds.h" /* ui_ds_text_ok 字表纪律 */
#include "ime_logic.h" /* ime_bar_fit 排版计算（纯逻辑，主机可测） */
#include <stdio.h>
#include <string.h>

/* 候选栏布局常量（320 宽条，左右 pad 2，候选与下页间距 2） */
#define UI_IME_BAR_W     320
#define UI_IME_BAR_PAD   2
#define UI_IME_ITEM_H    (UI_IME_BAR_H - 4) /* 28 */
#define UI_IME_ITEM_GAP  2
#define UI_IME_NEXT_W    48 /* “下页”小钮固定宽（2 汉字 32 + 左右留白） */
#define UI_IME_CAND_PAD  12 /* 候选按钮左右内边距合计（6+6） */
#define UI_IME_CAND_MIN_W 28
/* 候选区可用宽 = 条宽 - 左 pad - 候选/下页 gap - 下页钮 - 右 pad */
#define UI_IME_CAND_AVAIL \
    (UI_IME_BAR_W - UI_IME_BAR_PAD - UI_IME_ITEM_GAP - UI_IME_NEXT_W - UI_IME_BAR_PAD)

/* 候选栏容器（挂 s_kbd，绝对定位 y=0） */
static lv_obj_t *s_bar = NULL;
/* 9 个候选按钮（槽位按显示顺序复用，user_data 存服务端原始候选下标） */
static lv_obj_t *s_btns[UI_IME_CAND_MAX];
/* partial/提示 label（无候选时占候选区） */
static lv_obj_t *s_partial_lbl = NULL;
/* 最右“下页”钮 */
static lv_obj_t *s_next_btn = NULL;
static lv_obj_t *s_next_lbl = NULL;
static bool s_more = false;
static int s_shown_cands = 0; /* 当前显示的候选数（0=显示 partial） */
static char s_partial_buf[UI_IME_PARTIAL_MAX];

/* ---------- 候选/翻页回调 ---------- */

static void cand_cb(lv_event_t *e)
{
    lv_obj_t *btn = (lv_obj_t *)lv_event_get_target(e);
    int idx = (int)(intptr_t)lv_obj_get_user_data(btn);

    /* 委托给 ui_kbd 处理上屏（避免 ui_ime 依赖 ui_kbd 反向头） */
    extern void ui_ime_cand_pick(int idx);

    ui_ime_cand_pick(idx);
}

static void next_cb(lv_event_t *e)
{
    extern void ui_kbd_ime_next_page(void);

    (void)e;
    if (!s_more) {
        return; /* 无下一页：灰钮不响应 */
    }
    ui_kbd_ime_next_page();
}

/* ---------- 内部工具 ---------- */

/* 按钮通用外观（KBD 键域配色，候选栏与键盘同一视觉体系） */
static lv_obj_t *bar_btn_new(lv_obj_t *parent, const char *text, int w, int h)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_t *lbl = NULL;

    lv_obj_set_size(btn, w, h);
    lv_obj_set_style_pad_all(btn, 0, 0);
    lv_obj_set_style_radius(btn, 4, 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(UI_COL_KBD_KEY), 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(UI_COL_PRESSED), LV_STATE_PRESSED);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);

    lbl = lv_label_create(btn);
    lv_label_set_text(lbl, (NULL != text) ? text : "");
    lv_obj_set_style_text_font(lbl, UI_FONT_BODY, 0);
    lv_obj_set_style_text_color(lbl, lv_color_hex(UI_COL_TEXT_HI), 0);
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_DOT);
    lv_obj_set_width(lbl, (w > 8) ? (w - 8) : w);
    lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_center(lbl);
    return btn;
}

/* 刷新 partial/提示行显示（无候选时显示） */
static void partial_refresh(void)
{
    if (NULL == s_partial_lbl) {
        return;
    }
    if (s_shown_cands > 0) {
        lv_obj_add_flag(s_partial_lbl, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    lv_obj_set_pos(s_partial_lbl, UI_IME_BAR_PAD, UI_IME_BAR_PAD);
    lv_obj_set_size(s_partial_lbl, UI_IME_CAND_AVAIL, UI_IME_ITEM_H);
    if ('\0' == s_partial_buf[0]) {
        lv_label_set_text(s_partial_lbl, "");
    } else {
        lv_label_set_text(s_partial_lbl, s_partial_buf);
        (void)ui_ds_text_ok(s_partial_buf);
    }
    lv_obj_clear_flag(s_partial_lbl, LV_OBJ_FLAG_HIDDEN);
}

/* 下页钮可点态视觉 */
static void next_refresh(void)
{
    if (NULL == s_next_btn) {
        return;
    }
    lv_obj_set_style_bg_color(s_next_btn,
                              lv_color_hex(s_more ? UI_COL_KBD_KEY : UI_COL_DISABLED), 0);
    if (NULL != s_next_lbl) {
        lv_obj_set_style_text_color(s_next_lbl,
                                    lv_color_hex(s_more ? UI_COL_TEXT_HI : UI_COL_TEXT_LO), 0);
    }
    if (s_more) {
        lv_obj_add_flag(s_next_btn, LV_OBJ_FLAG_CLICKABLE);
    } else {
        lv_obj_remove_flag(s_next_btn, LV_OBJ_FLAG_CLICKABLE);
    }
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
    /* 候选栏容器：绝对定位在键盘容器顶部（y=0），高度 32 */
    s_bar = lv_obj_create(parent);
    lv_obj_remove_style_all(s_bar);
    lv_obj_set_size(s_bar, UI_IME_BAR_W, UI_IME_BAR_H);
    lv_obj_set_pos(s_bar, 0, 0);
    lv_obj_set_style_bg_color(s_bar, lv_color_hex(UI_COL_KBD_BG), 0);
    lv_obj_set_style_bg_opa(s_bar, LV_OPA_COVER, 0);
    lv_obj_remove_flag(s_bar, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_bar, LV_OBJ_FLAG_HIDDEN);
    s_shown_cands = 0;
    s_partial_buf[0] = '\0';
    s_more = false;

    /* 9 个候选按钮：几何由 ui_ime_set_cands 按文字宽动态摆，初始隐藏 */
    for (int i = 0; i < UI_IME_CAND_MAX; i++) {
        s_btns[i] = bar_btn_new(s_bar, "", 40, UI_IME_ITEM_H);
        lv_obj_set_pos(s_btns[i], UI_IME_BAR_PAD, UI_IME_BAR_PAD);
        lv_obj_set_user_data(s_btns[i], (void *)(intptr_t)i);
        lv_obj_add_event_cb(s_btns[i], cand_cb, LV_EVENT_CLICKED, NULL);
        lv_obj_add_flag(s_btns[i], LV_OBJ_FLAG_HIDDEN);
    }

    /* partial/提示 label（无候选时占候选区，DOT 截断） */
    s_partial_lbl = lv_label_create(s_bar);
    lv_label_set_text(s_partial_lbl, "");
    lv_obj_set_style_text_font(s_partial_lbl, UI_FONT_BODY, 0);
    lv_obj_set_style_text_color(s_partial_lbl, lv_color_hex(UI_COL_TEXT_LO), 0);
    lv_label_set_long_mode(s_partial_lbl, LV_LABEL_LONG_DOT);
    lv_obj_set_pos(s_partial_lbl, UI_IME_BAR_PAD, UI_IME_BAR_PAD);
    lv_obj_set_size(s_partial_lbl, UI_IME_CAND_AVAIL, UI_IME_ITEM_H);
    lv_obj_add_flag(s_partial_lbl, LV_OBJ_FLAG_HIDDEN);

    /* 最右“下页”小钮（始终占最右槽，无 more 时灰掉不可点） */
    s_next_btn = bar_btn_new(s_bar, "下页", UI_IME_NEXT_W, UI_IME_ITEM_H);
    lv_obj_set_pos(s_next_btn, UI_IME_BAR_W - UI_IME_BAR_PAD - UI_IME_NEXT_W, UI_IME_BAR_PAD);
    s_next_lbl = lv_obj_get_child(s_next_btn, 0);
    lv_obj_add_event_cb(s_next_btn, next_cb, LV_EVENT_CLICKED, NULL);
    next_refresh();
}

void ui_ime_destroy(void)
{
    /* 键盘重建/销毁的统一拆解路径（P0 键盘 UAF 根因）：候选栏对象在这里
     * 唯一一处删除，随后把指针全部置 NULL。之后任何 ui_ime_* 调用都安全 no-op。 */
    if (NULL != s_bar) {
        lv_obj_delete(s_bar);
        s_bar = NULL;
    }
    for (int i = 0; i < UI_IME_CAND_MAX; i++) {
        s_btns[i] = NULL;
    }
    s_partial_lbl = NULL;
    s_next_btn = NULL;
    s_next_lbl = NULL;
    s_shown_cands = 0;
    s_partial_buf[0] = '\0';
    s_more = false;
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

void ui_ime_set_cands(const char cands[][UI_IME_WORD_MAX], int n)
{
    int need_w[UI_IME_CAND_MAX];
    int orig[UI_IME_CAND_MAX];
    int valid = 0;
    ime_bar_fit_t fit;

    if (NULL == s_bar) {
        return;
    }
    if (n < 0) {
        n = 0;
    }
    if (n > UI_IME_CAND_MAX) {
        n = UI_IME_CAND_MAX;
    }
    /* 量出每个非空候选的按钮宽（文字像素宽 + 左右内边距），并记原下标 */
    for (int i = 0; i < n && NULL != cands; i++) {
        int tw = 0;
        int w = 0;

        if ('\0' == cands[i][0]) {
            continue;
        }
        tw = (int)lv_text_get_width(cands[i], (uint32_t)strlen(cands[i]), UI_FONT_BODY, 0);
        w = tw + UI_IME_CAND_PAD;
        if (w < UI_IME_CAND_MIN_W) {
            w = UI_IME_CAND_MIN_W;
        }
        need_w[valid] = w;
        orig[valid] = i;
        valid++;
    }
    ime_bar_fit(need_w, valid, UI_IME_CAND_AVAIL, UI_IME_ITEM_GAP, UI_IME_CAND_MAX, &fit);

    /* 隐藏全部槽位，再按 fit 结果逐个摆出/填字 */
    for (int i = 0; i < UI_IME_CAND_MAX; i++) {
        if (NULL != s_btns[i]) {
            lv_obj_add_flag(s_btns[i], LV_OBJ_FLAG_HIDDEN);
        }
    }
    {
        int x = UI_IME_BAR_PAD;

        for (int k = 0; k < fit.count; k++) {
            lv_obj_t *btn = s_btns[k];
            lv_obj_t *lbl = (NULL != btn) ? lv_obj_get_child(btn, 0) : NULL;
            int oi = orig[k];

            if (NULL == btn || NULL == lbl) {
                continue;
            }
            lv_obj_set_pos(btn, x, UI_IME_BAR_PAD);
            lv_obj_set_size(btn, fit.width[k], UI_IME_ITEM_H);
            if (NULL != lbl) {
                lv_obj_set_width(lbl, (fit.width[k] > 8) ? (fit.width[k] - 8) : fit.width[k]);
                lv_label_set_text(lbl, cands[oi]);
            }
            lv_obj_set_user_data(btn, (void *)(intptr_t)oi);
            lv_obj_clear_flag(btn, LV_OBJ_FLAG_HIDDEN);
            x += fit.width[k] + UI_IME_ITEM_GAP;
        }
    }
    s_shown_cands = fit.count;
    partial_refresh(); /* 有候选隐藏 partial，无候选显示已输入拼音 */
}

void ui_ime_set_partial(const char *partial)
{
    if (NULL == s_bar) {
        return;
    }
    if (NULL == partial || '\0' == partial[0]) {
        s_partial_buf[0] = '\0';
    } else {
        snprintf(s_partial_buf, sizeof(s_partial_buf), "%s", partial);
    }
    partial_refresh();
}

void ui_ime_set_more(bool more)
{
    s_more = more;
    next_refresh();
}

void ui_ime_reset(void)
{
    s_shown_cands = 0;
    s_partial_buf[0] = '\0';
    s_more = false;
    for (int i = 0; i < UI_IME_CAND_MAX; i++) {
        if (NULL != s_btns[i]) {
            lv_obj_add_flag(s_btns[i], LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (NULL != s_partial_lbl) {
        lv_label_set_text(s_partial_lbl, "");
        lv_obj_add_flag(s_partial_lbl, LV_OBJ_FLAG_HIDDEN);
    }
    next_refresh();
    ui_ime_hide();
}
