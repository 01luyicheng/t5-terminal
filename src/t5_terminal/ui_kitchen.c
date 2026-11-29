/**
 * @file ui_kitchen.c
 * @brief 厨房计时器页面实现：3 列并行计时 UI
 *
 * 布局（320x412 内容区，全部挂 s_root，弹窗也挂 s_root——M1 按需页规矩）：
 *   标题行 + 3 列（每列 102px）：命名钮 / 7 段管 MM:SS（17x34 数字）/ 状态行 /
 *   快捷时长 2x2（常用时长优先）/ ±5 分 / 主钮（开始-取消-知道了三态）。
 *   计时数据在 kitchen.c（模块级 1s timer），本页 250ms timer 只拉快照刷新；
 *   页面切走/销毁计时照走。
 *
 * 键盘规矩：命名弹窗的 textarea 点击时 ui_kbd_bind（ui_chat/ui_wifi 同款）；
 * on_hide / destroy 时若本页绑定过才 ui_kbd_unbind（M1：没绑过不误伤别页）。
 *
 * 误触保护：计时中"取消"弹二次确认（做饭手湿误触代价高）；"知道了"直达不
 * 确认（到点停止是高频操作，不该有摩擦）。
 */

#include "ui_kitchen.h"
#include "ui_font.h"
#include "ui_app.h"
#include "ui_kbd.h"
#include "ui_theme.h" /* 波 2b：设计令牌（按下态/圆角/弹窗遮罩规范） */

#include "kitchen.h"

#include "tal_api.h"

#include <stdio.h>
#include <stdint.h>
#include <string.h>

/* ---------- 7 段管（ui_sleep.c 同款千分比几何，缩小到 17x34） ---------- */

static const int16_t SEG_FRAC[7][4] = {
    {150, 0, 825, 137},   /* a */
    {700, 75, 975, 412},  /* b */
    {700, 575, 975, 912}, /* c */
    {150, 850, 825, 987}, /* d */
    {0, 575, 275, 912},   /* e */
    {0, 75, 275, 412},    /* f */
    {150, 425, 825, 562}, /* g */
};

static const uint8_t SEG_MAP[10] = {
    0x3F, 0x06, 0x5B, 0x4F, 0x66, 0x6D, 0x7D, 0x07, 0x7F, 0x6F,
};

typedef struct {
    lv_obj_t *digit[4][7];
    lv_obj_t *colon[2];
    uint32_t cur_color; /* 上次 applied 颜色（同值短路，见 seg_clock_color） */
} SEG_CLOCK_T;

static int seg_px(int permille, int base)
{
    return (permille * base + 500) / 1000;
}

static void seg_rect_new(lv_obj_t *parent, lv_obj_t *out[7], int dw, int dh, uint32_t color)
{
    for (int i = 0; i < 7; i++) {
        lv_obj_t *r = lv_obj_create(parent);

        lv_obj_remove_style_all(r);
        lv_obj_set_size(r, seg_px(SEG_FRAC[i][2], dw) - seg_px(SEG_FRAC[i][0], dw),
                        seg_px(SEG_FRAC[i][3], dh) - seg_px(SEG_FRAC[i][1], dh));
        lv_obj_set_pos(r, seg_px(SEG_FRAC[i][0], dw), seg_px(SEG_FRAC[i][1], dh));
        lv_obj_set_style_bg_color(r, lv_color_hex(color), 0);
        lv_obj_set_style_bg_opa(r, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(r, 2, 0);
        lv_obj_clear_flag(r, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(r, LV_OBJ_FLAG_HIDDEN);
        out[i] = r;
    }
}

static void seg_clock_new(lv_obj_t *parent, SEG_CLOCK_T *clk, int x, int y, int dw, int dh,
                          int gap, int colon_w, uint32_t color)
{
    int colon_x = x + 2 * (dw + gap) + (colon_w - dw) / 2;

    for (int d = 0; d < 4; d++) {
        lv_obj_t *cell = lv_obj_create(parent);

        lv_obj_remove_style_all(cell);
        lv_obj_clear_flag(cell, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_pos(cell, x + d * (dw + gap) + (d >= 2 ? colon_w : 0), y);
        lv_obj_set_size(cell, dw, dh);
        seg_rect_new(cell, clk->digit[d], dw, dh, color);
    }
    for (int i = 0; i < 2; i++) {
        lv_obj_t *dot = lv_obj_create(parent);

        lv_obj_remove_style_all(dot);
        lv_obj_clear_flag(dot, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_size(dot, colon_w, colon_w);
        lv_obj_set_pos(dot, colon_x, y + (0 == i ? dh * 3 / 10 : dh * 6 / 10));
        lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(dot, lv_color_hex(color), 0);
        lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
        lv_obj_add_flag(dot, LV_OBJ_FLAG_HIDDEN);
        clk->colon[i] = dot;
    }
}

static void seg_set_digit(lv_obj_t *segs[7], int digit)
{
    uint8_t map = (digit < 0) ? 0 : SEG_MAP[digit];

    for (int i = 0; i < 7; i++) {
        if (map & (1u << i)) {
            lv_obj_remove_flag(segs[i], LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(segs[i], LV_OBJ_FLAG_HIDDEN);
        }
    }
}

static void seg_clock_show(SEG_CLOCK_T *clk, int m, int s, bool colon_on)
{
    if (m > 99) {
        m = 99;
    }
    if (s > 59) {
        s = 59;
    }
    seg_set_digit(clk->digit[0], m / 10);
    seg_set_digit(clk->digit[1], m % 10);
    seg_set_digit(clk->digit[2], s / 10);
    seg_set_digit(clk->digit[3], s % 10);
    for (int i = 0; i < 2; i++) {
        if (colon_on) {
            lv_obj_remove_flag(clk->colon[i], LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(clk->colon[i], LV_OBJ_FLAG_HIDDEN);
        }
    }
}

static void seg_clock_color(SEG_CLOCK_T *clk, uint32_t color)
{
    if (clk->cur_color == color) {
        return; /* 同值短路（审查建议）：250ms 刷新里颜色多数不变，
                 * 省 30 个对象的样式失效/重绘 */
    }
    clk->cur_color = color;
    for (int d = 0; d < 4; d++) {
        for (int i = 0; i < 7; i++) {
            lv_obj_set_style_bg_color(clk->digit[d][i], lv_color_hex(color), 0);
        }
    }
    for (int i = 0; i < 2; i++) {
        lv_obj_set_style_bg_color(clk->colon[i], lv_color_hex(color), 0);
    }
}

/* ---------- 页面状态 ---------- */

#define KUI_COL_W   102
#define KUI_SEG_DW  17
#define KUI_SEG_DH  34
#define KUI_SEG_GAP 2
#define KUI_COLON_W 6

static const int COL_X[KTC_TIMER_MAX] = {2, 108, 214};

static lv_obj_t *s_root = NULL;
static lv_obj_t *s_lbl_hint = NULL;      /* 底部提示行 */

typedef struct {
    lv_obj_t *btn_name;                  /* 名字钮（无名字显示"命名"） */
    SEG_CLOCK_T clk;
    lv_obj_t *lbl_st;                    /* 状态行 */
    lv_obj_t *btn_quick[4];              /* 快捷时长 2x2 */
    lv_obj_t *btn_dec;                   /* -1 分 */
    lv_obj_t *btn_inc;                   /* +1 分 */
    lv_obj_t *btn_main;                  /* 开始/取消/知道了 */
    uint32_t set_min;                    /* 自定义设定值（±5 分步进编辑） */
    char edit_name[16];                  /* UI 侧编辑名（启动时传数据层） */
} KUI_COL_T;

static KUI_COL_T s_col[KTC_TIMER_MAX];

/* 弹窗（挂 s_root，动态建/删） */
static lv_obj_t *s_dlg_cancel = NULL;    /* 取消二次确认 */
static int s_cancel_col = -1;
static lv_obj_t *s_dlg_name = NULL;      /* 命名弹窗 */
static lv_obj_t *s_dlg_ta = NULL;        /* 命名输入框 */
static int s_name_col = -1;
static lv_obj_t *s_kbd_ta = NULL;        /* 本页 bind 过的 textarea（unbind 义务） */

static lv_timer_t *s_timer = NULL;
static bool s_visible = false;
static uint32_t s_tick = 0;

/* ---------- 基础控件 ---------- */

static lv_obj_t *label_new(lv_obj_t *parent, const char *text, uint32_t color)
{
    lv_obj_t *lbl = lv_label_create(parent);

    lv_label_set_text(lbl, text);
    lv_obj_set_style_text_font(lbl, &lv_font_cjk_16, 0);
    lv_obj_set_style_text_color(lbl, lv_color_hex(color), 0);
    lv_obj_clear_flag(lbl, LV_OBJ_FLAG_CLICKABLE);

    return lbl;
}

static lv_obj_t *btn_new(lv_obj_t *parent, int x, int y, int w, int h, const char *text,
                         uint32_t bg, lv_event_cb_t cb)
{
    lv_obj_t *btn = lv_button_create(parent);

    lv_obj_set_pos(btn, x, y);
    lv_obj_set_size(btn, w, h);
    lv_obj_set_style_bg_color(btn, lv_color_hex(bg), 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(UI_COL_PRESSED), LV_STATE_PRESSED);
    lv_obj_set_style_radius(btn, UI_RADIUS, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_pad_all(btn, 0, 0);

    lv_obj_t *lbl = label_new(btn, text, 0xffffff);

    lv_obj_center(lbl);
    if (NULL != cb) {
        lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);
    }

    return btn;
}

/* UTF-8 安全截断（kitchen.c __utf8_fit 同款，独立交付各自带一份） */
static size_t __utf8_fit(const char *s, size_t cap)
{
    size_t used = 0;
    size_t i = 0;

    while (s[i]) {
        uint8_t c = (uint8_t)s[i];
        size_t len = (c < 0x80)       ? 1
                     : ((c & 0xE0) == 0xC0) ? 2
                     : ((c & 0xF0) == 0xE0) ? 3
                     : ((c & 0xF8) == 0xF0) ? 4
                                            : 1;

        if (used + len > cap) {
            break;
        }
        used += len;
        i += len;
    }

    return used;
}

/* 名字钮文字：编辑名优先，其次数据层保留名，再否则"命名" */
static void refresh_name_btn(int i, const KTC_TIMER_T *lanes){
    const char *text;
    lv_obj_t *lbl = lv_obj_get_child(s_col[i].btn_name, 0);

    if ('\0' != s_col[i].edit_name[0]) {
        text = s_col[i].edit_name;
    } else if ('\0' != lanes[i].name[0]) {
        text = lanes[i].name;
    } else {
        text = "命名";
    }
    lv_label_set_text(lbl, text);
    lv_obj_center(lbl);
}

/* ---------- 快捷时长槽位（常用时长优先，默认 1/3/5/10 补足） ---------- */

static void quick_slots(int i, uint32_t out[4], int *out_n)
{
    uint32_t rec[KTC_RECENT_N];
    int n = 0;
    int rec_n = 0;

    (void)kitchen_recent(i, rec, &rec_n);
    for (int k = 0; k < rec_n && n < 4; k++) {
        out[n++] = rec[k];
    }
    {
        static const uint32_t DEF[4] = {1, 3, 5, 10};

        for (int k = 0; k < 4 && n < 4; k++) {
            bool dup = false;

            for (int j = 0; j < n; j++) {
                if (out[j] == DEF[k]) {
                    dup = true;
                    break;
                }
            }
            if (!dup) {
                out[n++] = DEF[k];
            }
        }
    }
    *out_n = n;
}

static void refresh_quick_btns(int i)
{
    uint32_t slots[4];
    int n = 0;
    char buf[12];

    quick_slots(i, slots, &n);
    for (int k = 0; k < 4; k++) {
        lv_obj_t *lbl = lv_obj_get_child(s_col[i].btn_quick[k], 0);

        if (k < n) {
            snprintf(buf, sizeof(buf), "%u分", (unsigned)slots[k]);
            lv_label_set_text(lbl, buf);
            lv_obj_clear_flag(s_col[i].btn_quick[k], LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(s_col[i].btn_quick[k], LV_OBJ_FLAG_HIDDEN);
        }
        lv_obj_center(lbl);
    }
}

/* ---------- 弹窗 ---------- */

static void dlg_close_cancel(void)
{
    if (NULL != s_dlg_cancel) {
        lv_obj_del(s_dlg_cancel);
        s_dlg_cancel = NULL;
    }
    s_cancel_col = -1;
}

static void dlg_cancel_ok_cb(lv_event_t *e)
{
    (void)e;

    if (s_cancel_col >= 0) {
        kitchen_cancel(s_cancel_col); /* UI 已确认，数据层直接执行 */
    }
    dlg_close_cancel();
}

static void dlg_cancel_no_cb(lv_event_t *e)
{
    (void)e;
    dlg_close_cancel();
}

static void dlg_build_cancel(int i, const KTC_TIMER_T *lanes)
{
    char buf[48];
    lv_obj_t *scrim = NULL;
    lv_obj_t *panel = NULL;

    dlg_close_cancel(); /* 幂等：重复触发先关旧的 */

    /* 波 2b：黑 60% 遮罩（UI_MODAL 规范），点遮罩 = 不取消 */
    scrim = lv_obj_create(s_root);
    lv_obj_remove_style_all(scrim);
    lv_obj_set_pos(scrim, 0, 0);
    lv_obj_set_size(scrim, 320, 412);
    lv_obj_set_style_bg_color(scrim, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(scrim, UI_MODAL_SCRIM_OPA, 0);
    lv_obj_add_flag(scrim, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(scrim, dlg_cancel_no_cb, LV_EVENT_CLICKED, NULL);

    panel = lv_obj_create(scrim);
    lv_obj_set_pos(panel, 10, 120);
    lv_obj_set_size(panel, UI_MODAL_PANEL_W, 140);
    lv_obj_set_style_bg_color(panel, lv_color_hex(UI_COL_CARD), 0);
    lv_obj_set_style_radius(panel, UI_RADIUS_MODAL, 0);
    lv_obj_set_style_border_color(panel, lv_color_hex(0xf59e0b), 0);
    lv_obj_remove_flag(panel, LV_OBJ_FLAG_SCROLLABLE);

    if ('\0' != s_col[i].edit_name[0]) {
        snprintf(buf, sizeof(buf), "确认取消「%s」的计时？", s_col[i].edit_name);
    } else if ('\0' != lanes[i].name[0]) {
        snprintf(buf, sizeof(buf), "确认取消「%s」的计时？", lanes[i].name);
    } else {
        snprintf(buf, sizeof(buf), "确认取消第 %d 路计时？", i + 1);
    }
    {
        lv_obj_t *lbl = label_new(panel, buf, UI_COL_WARN);

        lv_obj_set_pos(lbl, 12, 14);
    }
    btn_new(panel, 16, 84, 130, 40, "取消计时", UI_COL_DANGER, dlg_cancel_ok_cb);
    btn_new(panel, 154, 84, 130, 40, "不取消", UI_COL_MODAL_CANCEL, dlg_cancel_no_cb);

    s_dlg_cancel = scrim;
    s_cancel_col = i;
}

static void dlg_close_name(void)
{
    if (NULL != s_dlg_name) {
        lv_obj_del(s_dlg_name); /* textarea 随弹窗销毁 */
        s_dlg_name = NULL;
        s_dlg_ta = NULL;
    }
    if (NULL != s_kbd_ta) {
        ui_kbd_unbind(); /* 键盘隐藏 + 解绑（M1 规矩：本页 bind 过才有义务） */
        s_kbd_ta = NULL;
    }
    s_name_col = -1;
}

static void dlg_name_ok_cb(lv_event_t *e)
{
    const char *txt;
    int i;
    (void)e;

    i = s_name_col;
    txt = (NULL != s_dlg_ta) ? lv_textarea_get_text(s_dlg_ta) : "";

    if (i >= 0 && i < KTC_TIMER_MAX) {
        /* 安全截断（不切半汉字）；空串 = 清除名字 */
        size_t n = __utf8_fit(txt, sizeof(s_col[i].edit_name) - 1);

        memset(s_col[i].edit_name, 0, sizeof(s_col[i].edit_name));
        memcpy(s_col[i].edit_name, txt, n);
    }
    dlg_close_name();

    {
        KTC_TIMER_T lanes[KTC_TIMER_MAX];

        (void)kitchen_status(lanes);
        refresh_name_btn(i, lanes);
    }
}

static void dlg_name_quick_cb(lv_event_t *e)
{
    lv_obj_t *btn = lv_event_get_target(e);
    const char *name = (const char *)lv_event_get_user_data(e);

    (void)btn;
    if (NULL != s_dlg_ta) {
        lv_textarea_set_text(s_dlg_ta, name); /* "无" 传空串 = 清除 */
    }
}

static void dlg_name_ta_cb(lv_event_t *e)
{
    lv_obj_t *ta = lv_event_get_target(e);

    (void)e;
    ui_kbd_bind(ta); /* 点击输入框唤起软键盘（ui_chat/ui_wifi 同款惯例） */
    s_kbd_ta = ta;
}

static void dlg_build_name(int i)
{
    static const char *const QUICK[6] = {"汤", "饭", "排骨", "蛋", "面", ""};
    char buf[24];

    dlg_close_name(); /* 幂等 */

    s_dlg_name = lv_obj_create(s_root);
    /* 固定挂顶部（wave3b 真机修复 §4）：原 y=84、确定按钮 y=190（屏幕
     * 274~308），与软键盘顶（屏幕 480-196=284，键帽 34→36 后）冲突——点输入框唤起键盘后
     * "确定"下半截被键帽盖住，点上半截=点到键盘。上移后弹窗 8~168，全窗
     * 口避让键盘，不依赖键盘 show 事件（收到弹窗即已是最终位置） */
    lv_obj_set_pos(s_dlg_name, 10, 8);
    lv_obj_set_size(s_dlg_name, 300, 160);
    lv_obj_set_style_bg_color(s_dlg_name, lv_color_hex(UI_COL_CARD), 0);
    lv_obj_set_style_radius(s_dlg_name, UI_RADIUS_MODAL, 0);
    lv_obj_set_style_border_color(s_dlg_name, lv_color_hex(UI_COL_ACCENT), 0);

    snprintf(buf, sizeof(buf), "第 %d 路名称（可留空）", i + 1);
    {
        lv_obj_t *lbl = label_new(s_dlg_name, buf, UI_COL_TEXT_HI);

        lv_obj_set_pos(lbl, 12, 8);
    }

    s_dlg_ta = lv_textarea_create(s_dlg_name);
    lv_obj_set_pos(s_dlg_ta, 12, 30);
    lv_obj_set_size(s_dlg_ta, 276, 36);
    lv_textarea_set_max_length(s_dlg_ta, 15);      /* 最多 5 汉字（UI 显示层） */
    lv_textarea_set_one_line(s_dlg_ta, true);
    lv_obj_add_event_cb(s_dlg_ta, dlg_name_ta_cb, LV_EVENT_CLICKED, NULL);
    if ('\0' != s_col[i].edit_name[0]) {
        lv_textarea_set_text(s_dlg_ta, s_col[i].edit_name);
    }

    for (int k = 0; k < 6; k++) {
        /* cb 传 NULL：只挂一次带 user_data 的事件。btn_new 的 cb 参数也会挂
         * CLICKED，重复挂会连触发两次且第一次 user_data=NULL（set_text(NULL)）。
         * 波 2b：26 高 → 40（间距 48→46 收进面板内沿） */
        lv_obj_t *b = btn_new(s_dlg_name, 12 + k * 46, 74, 44, 40, QUICK[k][0] ? QUICK[k] : "无",
                              UI_COL_BORDER, NULL);

        lv_obj_add_event_cb(b, dlg_name_quick_cb, LV_EVENT_CLICKED, (void *)QUICK[k]);
    }

    btn_new(s_dlg_name, 12, 118, 276, 40, "确定", UI_COL_TEAL, dlg_name_ok_cb); /* 快捷行(74~114)下方 4px，键盘弹出也可见 */

    s_name_col = i;
}

/* ---------- 事件 ---------- */

static void back_btn_cb(lv_event_t *e)
{
    (void)e;
    /* v0.12 集成适配：wip 版写 UI_APP_ID_HOME（wip_wave3b INTEGRATION §4.1 的
     * 枚举草案，未集成）；现行注册表无 HOME，按需页"返回"回启动器
     * （ui_pomo.c back_btn_cb 同款惯例） */
    ui_app_launch(UI_APP_ID_LAUNCHER);
}

static void name_btn_cb(lv_event_t *e)
{
    lv_obj_t *btn = lv_event_get_target(e);
    int i = (int)(intptr_t)lv_obj_get_user_data(btn);

    dlg_build_name(i);
}

static void quick_cb(lv_event_t *e)
{
    lv_obj_t *btn = lv_event_get_target(e);
    int i = (int)(intptr_t)lv_obj_get_user_data(btn);
    uint32_t slots[4];
    int n = 0;
    int slot = -1;

    for (int k = 0; k < 4; k++) {
        if (s_col[i].btn_quick[k] == btn) {
            slot = k;
            break;
        }
    }
    if (slot < 0) {
        return;
    }
    quick_slots(i, slots, &n);
    if (slot >= n) {
        return;
    }

    s_col[i].set_min = slots[slot]; /* 快捷时长同时成为该列设定值 */
    kitchen_start(i, slots[slot], ('\0' != s_col[i].edit_name[0]) ? s_col[i].edit_name : NULL);
    refresh_quick_btns(i); /* 常用时长刚记了一笔，槽位顺序可能变化 */
}

static void dec_inc_cb(lv_event_t *e)
{
    lv_obj_t *btn = lv_event_get_target(e);
    int i = (int)(intptr_t)lv_obj_get_user_data(btn);
    KTC_TIMER_T lanes[KTC_TIMER_MAX];

    if (!kitchen_status(lanes) || KTC_ST_IDLE != lanes[i].st) {
        return; /* 仅未计时态可编辑设定值 */
    }
    /* 波 2b：±1 分 → ±5 分步进（做饭场景减少连点；细调交给快捷时长直达） */
    if (s_col[i].btn_inc == btn) {
        s_col[i].set_min = (s_col[i].set_min + 5 > KTC_MAX_MIN) ? KTC_MAX_MIN : s_col[i].set_min + 5;
    } else {
        s_col[i].set_min = (s_col[i].set_min <= 5) ? 1 : s_col[i].set_min - 5;
    }
}

static void main_btn_cb(lv_event_t *e)
{
    lv_obj_t *btn = lv_event_get_target(e);
    int i = (int)(intptr_t)lv_obj_get_user_data(btn);
    KTC_TIMER_T lanes[KTC_TIMER_MAX];

    if (!kitchen_status(lanes)) {
        return;
    }
    if (KTC_ST_IDLE == lanes[i].st) {
        s_col[i].set_min = (0 == s_col[i].set_min) ? 1 : s_col[i].set_min;
        kitchen_start(i, s_col[i].set_min,
                      ('\0' != s_col[i].edit_name[0]) ? s_col[i].edit_name : NULL);
        refresh_quick_btns(i);
    } else if (KTC_ST_RUN == lanes[i].st) {
        dlg_build_cancel(i, lanes); /* 误触保护：二次确认 */
    } else if (KTC_ST_RING == lanes[i].st) {
        kitchen_ack(i); /* 到点停止高频操作，不设确认 */
    }
}

/* ---------- 刷新 ---------- */

static void refresh(void)
{
    KTC_TIMER_T lanes[KTC_TIMER_MAX];
    bool blink = (0 != (s_tick & 0x1));
    char buf[48];
    int rings = kitchen_ring_count();

    if (!kitchen_status(lanes)) {
        return;
    }

    for (int i = 0; i < KTC_TIMER_MAX; i++) {
        KUI_COL_T *c = &s_col[i];
        const KTC_TIMER_T *ln = &lanes[i];
        lv_obj_t *lbl = lv_obj_get_child(c->btn_main, 0);

        /* 7 段管：IDLE 显设定值 / RUN 显剩余 / RING 00:00 闪红。
         * RING 闪烁对色保留字面量：亮红 0xef4444 是"到点警示闪烁"非错误文本
         * （UI_COL_ERR_TEXT 语义不符），暗红 0x7f1d1d 无对应宏——成对取值
         * 不拆，波 2c 注明豁免 */
        if (KTC_ST_RUN == ln->st) {
            seg_clock_show(&c->clk, (int)(ln->remain_s / 60u), (int)(ln->remain_s % 60u), blink);
            seg_clock_color(&c->clk, UI_COL_ACCENT);
        } else if (KTC_ST_RING == ln->st) {
            seg_clock_show(&c->clk, 0, 0, blink);
            seg_clock_color(&c->clk, blink ? 0xef4444u : 0x7f1d1du);
        } else {
            seg_clock_show(&c->clk, (int)c->set_min, 0, false);
            seg_clock_color(&c->clk, UI_COL_DISABLED);
        }

        /* 状态行 */
        if (KTC_ST_RUN == ln->st) {
            lv_label_set_text(c->lbl_st, "计时中");
            lv_obj_set_style_text_color(c->lbl_st, lv_color_hex(UI_COL_ACCENT), 0);
        } else if (KTC_ST_RING == ln->st) {
            lv_label_set_text(c->lbl_st, "到点！");
            lv_obj_set_style_text_color(c->lbl_st, lv_color_hex(UI_COL_ERR_TEXT), 0);
        } else {
            lv_label_set_text(c->lbl_st, "未计时");
            lv_obj_set_style_text_color(c->lbl_st, lv_color_hex(UI_COL_TEXT_LO), 0);
        }

        /* 主钮三态（颜色随语义切换）：开始=主色 / 运行取消=暖橙（忙碌）/
         * 到点知道了=深绿（止铃确认），波 2c 全部收编令牌 */
        if (KTC_ST_IDLE == ln->st) {
            lv_label_set_text(lbl, "开始");
            lv_obj_set_style_bg_color(c->btn_main, lv_color_hex(UI_COL_PRIMARY), 0);
        } else if (KTC_ST_RUN == ln->st) {
            lv_label_set_text(lbl, "取消");
            lv_obj_set_style_bg_color(c->btn_main, lv_color_hex(UI_COL_AMBER), 0);
        } else {
            lv_label_set_text(lbl, "知道了");
            lv_obj_set_style_bg_color(c->btn_main, lv_color_hex(UI_COL_OK_DEEP), 0);
        }
        lv_obj_center(lbl);

        refresh_name_btn(i, lanes);
    }

    /* 底部提示行（波 2b：说明书式静态文案 → 上下文提示） */
    if (rings > 0) {
        snprintf(buf, sizeof(buf), "到点 %d 路，按知道了停止（多路按先后响）", rings);
        lv_label_set_text(s_lbl_hint, buf);
        lv_obj_set_style_text_color(s_lbl_hint, lv_color_hex(UI_COL_ERR_TEXT), 0);
    } else if (kitchen_busy()) {
        lv_label_set_text(s_lbl_hint, "到点自动响铃，可在任意页面听到");
        lv_obj_set_style_text_color(s_lbl_hint, lv_color_hex(UI_COL_TEXT_MID), 0);
    } else {
        lv_label_set_text(s_lbl_hint, "点快捷时长直达；加减调自定义时长");
        lv_obj_set_style_text_color(s_lbl_hint, lv_color_hex(UI_COL_TEXT_LO), 0);
    }
}

static void timer_cb(lv_timer_t *t)
{
    (void)t;

    if (NULL == s_root) {
        return;
    }
    if (!s_visible) {
        return; /* 页面隐藏停刷新；kitchen.c 模块 timer 照走（计时/响铃不停） */
    }
    s_tick++;
    refresh();
}

/* ---------- 页面构建 ---------- */

void ui_kitchen_create(lv_obj_t *parent)
{
    kitchen_init(); /* 幂等：模块 timer / 铃 / KV 记忆 */

    s_root = lv_obj_create(parent);
    lv_obj_remove_style_all(s_root);
    lv_obj_set_pos(s_root, 0, 0);
    lv_obj_set_size(s_root, 320, 412);
    lv_obj_clear_flag(s_root, LV_OBJ_FLAG_SCROLLABLE);

    {
        lv_obj_t *lbl = label_new(s_root, "厨房计时", UI_COL_TEXT_HI);

        lv_obj_set_pos(lbl, 8, 12);
    }
    btn_new(s_root, 262, 0, 50, 40, "返回", UI_COL_BORDER, back_btn_cb);

    for (int i = 0; i < KTC_TIMER_MAX; i++) {
        KUI_COL_T *c = &s_col[i];
        int x = COL_X[i];

        memset(c, 0, sizeof(*c));
        c->set_min = 3;

        /* 名字钮（波 2b：22 高 → 40） */
        c->btn_name = btn_new(s_root, x, 28, KUI_COL_W, 40, "命名", UI_COL_BORDER, name_btn_cb);
        lv_obj_set_user_data(c->btn_name, (void *)(intptr_t)i);
        {
            lv_obj_t *lbl = lv_obj_get_child(c->btn_name, 0);

            lv_obj_set_width(lbl, KUI_COL_W - 8);
            lv_label_set_long_mode(lbl, LV_LABEL_LONG_DOT);
        }

        seg_clock_new(s_root, &c->clk, x + 11, 72, KUI_SEG_DW, KUI_SEG_DH, KUI_SEG_GAP,
                      KUI_COLON_W, UI_COL_DISABLED);

        c->lbl_st = label_new(s_root, "未计时", UI_COL_TEXT_LO);
        lv_obj_set_pos(c->lbl_st, x + 17, 108);

        /* 快捷时长 2x2（常用时长优先，见 quick_slots；波 2b：24 高 → 40） */
        for (int k = 0; k < 4; k++) {
            int bx = x + ((0 == (k & 1)) ? 0 : 53);
            int by = 128 + (k >> 1) * 44;

            c->btn_quick[k] = btn_new(s_root, bx, by, 49, 40, "-", UI_COL_TEAL, quick_cb);
            lv_obj_set_user_data(c->btn_quick[k], (void *)(intptr_t)i);
        }

        /* ±5 分步进（波 2b：±1 分 24 高 → ±5 分 40 高，减少连点） */
        c->btn_dec = btn_new(s_root, x, 216, 49, 40, "-5分", UI_COL_BORDER, dec_inc_cb);
        lv_obj_set_user_data(c->btn_dec, (void *)(intptr_t)i);
        c->btn_inc = btn_new(s_root, x + 53, 216, 49, 40, "+5分", UI_COL_BORDER, dec_inc_cb);
        lv_obj_set_user_data(c->btn_inc, (void *)(intptr_t)i);

        c->btn_main = btn_new(s_root, x, 260, KUI_COL_W, 40, "开始", UI_COL_PRIMARY, main_btn_cb);
        lv_obj_set_user_data(c->btn_main, (void *)(intptr_t)i);
    }

    /* 每列设定值初值 = 常用时长的第一名（无记忆用 3 分），快捷槽位随之 */
    for (int i = 0; i < KTC_TIMER_MAX; i++) {
        uint32_t slots[4];
        int n = 0;

        quick_slots(i, slots, &n);
        if (n > 0) {
            s_col[i].set_min = slots[0];
        }
        refresh_quick_btns(i);
    }

    s_lbl_hint = label_new(s_root, "点快捷时长直达；加减调自定义时长", UI_COL_TEXT_LO);
    lv_obj_set_pos(s_lbl_hint, 8, 380);
    lv_obj_set_width(s_lbl_hint, 304);
    lv_label_set_long_mode(s_lbl_hint, LV_LABEL_LONG_DOT);

    s_timer = lv_timer_create(timer_cb, 250, NULL);

    PR_NOTICE("KITCHEN page ready");
}

void ui_kitchen_on_show(void)
{
    s_visible = true;
}

void ui_kitchen_on_hide(void)
{
    s_visible = false;
    if (NULL != s_kbd_ta) {
        ui_kbd_unbind(); /* 收键盘：输入回调不许悬垂到隐藏页 */
        s_kbd_ta = NULL;
    }
    dlg_close_cancel();
    dlg_close_name();
}

void ui_kitchen_destroy(void)
{
    if (NULL != s_timer) {
        lv_timer_del(s_timer);
        s_timer = NULL;
    }
    if (NULL != s_kbd_ta) {
        ui_kbd_unbind();
        s_kbd_ta = NULL;
    }
    if (NULL != s_root) {
        lv_obj_del(s_root); /* 连带回收两个弹窗与全部列对象 */
        s_root = NULL;
    }
    for (int i = 0; i < KTC_TIMER_MAX; i++) {
        memset(&s_col[i], 0, sizeof(s_col[i]));
    }
    s_dlg_cancel = NULL;
    s_dlg_name = NULL;
    s_dlg_ta = NULL;
    s_cancel_col = -1;
    s_name_col = -1;
    s_lbl_hint = NULL;
    s_visible = false;
    s_tick = 0;

    /* 模块级 timer 的"跨页豁免"条款（INTEGRATION §4.3）：有活动会话时
     * timer 必须残留（计时/响铃跨页照走；残留前提 = 回调零 LVGL 访问，
     * kitchen __tick_cb 只碰数据层）；无活动会话则顺手回收（删 timer/放
     * 铃缓冲），不留空转 timer——下次进页 kitchen_init 完整重建 */
    if (!kitchen_busy()) {
        kitchen_deinit();
    }

    PR_NOTICE("KITCHEN page destroyed");
}

bool ui_kitchen_visible(void)
{
    return s_visible;
}
