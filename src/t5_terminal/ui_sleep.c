/**
 * @file ui_sleep.c
 * @brief 睡眠盒页面实现：白噪音 / 睡前模式 / 渐亮闹钟
 *
 * 布局（320x412 内容区，全部挂 s_root，弹层也挂 s_root——M1 按需页规矩）：
 *   标题行 / 白噪音（类型+音量+开关）/ 睡前模式（时长+开始；运行中换剩余时间
 *   +继续睡+结束）/ 闹钟（开关+HH:MM 步进+状态行）。
 * 响铃时由 250ms timer 检测状态自动建"起床啦"全页弹层，点按任意处停止。
 *
 * 线程约定：本文件全在 LVGL 线程；白噪音/闹钟在 sleepbox.c 工作线程，UI 定时
 * 器只读快照 + 置请求标志。页面隐藏（on_hide）不停声音——声音属于数据层，
 * 屏幕亮度交还 ui_power 状态机；60s 无操作自动"继续睡"只在页面可见时生效
 * （防在别的页面上摸黑息屏）。
 */

#include "ui_sleep.h"
#include "ui_font.h"
#include "ui_app.h"
#include "ui_theme.h" /* 波 2b：设计令牌（按下态/圆角/标题色统一） */

#include "sleepbox.h"

#include "tal_api.h"

#include <stdio.h>
#include <string.h>

/* ---------- 7 段管（对照 ui_pomo.c 40x80 几何，按千分比缩放出两种尺寸） ---------- */

/* 段几何千分比（相对数字容器 w/h）：bit0=a顶 1=b右上 2=c右下 3=d底 4=e左下 5=f左上 6=g中 */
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
    int dw;
    int dh;
} SEG_CLOCK_T;

/* 千分比 -> 像素（四舍五入） */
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
        lv_obj_add_flag(r, LV_OBJ_FLAG_HIDDEN); /* 初始全灭 */
        out[i] = r;
    }
}

/* 建一组 4 位 + 冒号（x,y 为左上角；colon_w 冒号点直径） */
static void seg_clock_new(lv_obj_t *parent, SEG_CLOCK_T *clk, int x, int y, int dw, int dh,
                          int gap, int colon_w, uint32_t color)
{
    int colon_x = x + 2 * (dw + gap) + (colon_w - dw) / 2;

    clk->dw = dw;
    clk->dh = dh;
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

static void seg_clock_show(SEG_CLOCK_T *clk, int h, int m, bool colon_on)
{
    if (h > 99) {
        h = 99;
    }
    if (m > 99) {
        m = 99;
    }
    seg_set_digit(clk->digit[0], h / 10);
    seg_set_digit(clk->digit[1], h % 10);
    seg_set_digit(clk->digit[2], m / 10);
    seg_set_digit(clk->digit[3], m % 10);
    for (int i = 0; i < 2; i++) {
        if (colon_on) {
            lv_obj_remove_flag(clk->colon[i], LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(clk->colon[i], LV_OBJ_FLAG_HIDDEN);
        }
    }
}

/* 注：ui_sleep 页两个 7 段管颜色固定（剩余=蓝 / 闹钟=黄），无 seg_clock_color
 * ——初版的静态副本无人调用（-Wall 会报 unused-function），审查修复时删除；
 * 需要变色的 ui_kitchen 版带同值短路，见 ui_kitchen.c */

/* ---------- 页面状态 ---------- */

#define SLEEP_ROOT_W 320
#define SLEEP_ROOT_H 412

static lv_obj_t *s_root = NULL;
static lv_obj_t *s_lbl_status = NULL;   /* 底部状态行 */
static lv_obj_t *s_lbl_noise_st = NULL; /* 白噪音行状态字 */
static lv_obj_t *s_lbl_alarm_st = NULL; /* 闹钟区状态字 */

/* 白噪音 */
static lv_obj_t *s_btn_rain = NULL;
static lv_obj_t *s_btn_fan = NULL;
static lv_obj_t *s_btn_v0 = NULL;
static lv_obj_t *s_btn_v1 = NULL;
static lv_obj_t *s_btn_v2 = NULL;
static lv_obj_t *s_btn_noise = NULL; /* 白噪音 开/关 toggle */

/* 睡前模式 */
static lv_obj_t *s_btn_m30 = NULL;
static lv_obj_t *s_btn_m60 = NULL;
static lv_obj_t *s_btn_m90 = NULL;
static lv_obj_t *s_btn_sleep_start = NULL;
static lv_obj_t *s_box_sleep_run = NULL; /* 运行中容器：剩余 seg + 继续睡/结束 */
static SEG_CLOCK_T s_clk_run;
static lv_obj_t *s_btn_cont = NULL;
static lv_obj_t *s_btn_end = NULL;
static uint32_t s_sel_min = 30; /* 选中的睡前时长 */

/* 闹钟 */
static lv_obj_t *s_btn_alarm_en = NULL;
static SEG_CLOCK_T s_clk_alarm;
static lv_obj_t *s_btn_h_dec = NULL;
static lv_obj_t *s_btn_h_inc = NULL;
static lv_obj_t *s_btn_m_dec = NULL;
static lv_obj_t *s_btn_m_inc = NULL;
static uint8_t s_set_h = 7; /* 编辑副本（确定时机见 SET 说明） */
static uint8_t s_set_m = 30;

/* 响铃弹层（动态建/删，挂 s_root） */
static lv_obj_t *s_overlay = NULL;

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

/* 双态按钮文本与颜色（选中高亮；未选中底 = 描边灰） */
static void btn_set_state(lv_obj_t *btn, const char *text, bool on, uint32_t bg_on)
{
    lv_obj_t *lbl = lv_obj_get_child(btn, 0);

    lv_label_set_text(lbl, text);
    lv_obj_set_style_bg_color(btn, lv_color_hex(on ? bg_on : UI_COL_BORDER), 0);
}

/* ---------- 响铃弹层 ---------- */

static void overlay_click_cb(lv_event_t *e)
{
    (void)e;
    sleepbox_alarm_stop(); /* 任意触摸停止：线程停铃、释放亮度 */
}

static void overlay_build(const SLP_STATUS_T *st)
{
    lv_obj_t *lbl;
    char buf[40];

    s_overlay = lv_obj_create(s_root);
    lv_obj_remove_style_all(s_overlay);
    lv_obj_set_pos(s_overlay, 0, 0);
    lv_obj_set_size(s_overlay, SLEEP_ROOT_W, SLEEP_ROOT_H);
    lv_obj_set_style_bg_color(s_overlay, lv_color_hex(0x450a0a), 0);
    lv_obj_set_style_bg_opa(s_overlay, LV_OPA_COVER, 0);
    lv_obj_add_flag(s_overlay, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_overlay, overlay_click_cb, LV_EVENT_CLICKED, NULL);

    /* "起床啦"大字：16px 点阵 3x 缩放（48px 视觉，锯齿可接受——闹钟场景） */
    lbl = label_new(s_overlay, "起床啦", 0xfca5a5);
    lv_obj_set_style_transform_scale_x(lbl, LV_SCALE_NONE * 3, 0);
    lv_obj_set_style_transform_scale_y(lbl, LV_SCALE_NONE * 3, 0);
    lv_obj_align(lbl, LV_ALIGN_CENTER, 0, -70);
    /* pivot 补中心（wave3b 真机修复 §6）：v9 transform pivot 默认 (0,0)=对象
     * 左上角，3x 放大整体甩向右下、半个字出屏。布局落定后取实际宽高的一半
     * 作为 pivot，缩放围绕自身中心膨胀，视觉中心仍在 -70 处 */
    lv_obj_update_layout(lbl);
    lv_obj_set_style_transform_pivot_x(lbl, lv_obj_get_width(lbl) / 2, 0);
    lv_obj_set_style_transform_pivot_y(lbl, lv_obj_get_height(lbl) / 2, 0);

    snprintf(buf, sizeof(buf), "闹钟 %02u:%02u", (unsigned)st->alarm_h, (unsigned)st->alarm_m);
    lbl = label_new(s_overlay, buf, 0xffffff);
    lv_obj_align(lbl, LV_ALIGN_CENTER, 0, -10);

    lbl = label_new(s_overlay, "点按任意处停止", 0x94a3b8);
    lv_obj_align(lbl, LV_ALIGN_CENTER, 0, 60);
}

/* ---------- 刷新 ---------- */

static void refresh(const SLP_STATUS_T *st)
{
    bool blink = (0 != (s_tick & 0x1));
    char buf[48];

    /* 白噪音类型/音量/开关按钮态 */
    btn_set_state(s_btn_rain, "雨声", SLP_NOISE_RAIN == st->noise_type, UI_COL_PRIMARY);
    btn_set_state(s_btn_fan, "风扇声", SLP_NOISE_FAN == st->noise_type, UI_COL_PRIMARY);
    btn_set_state(s_btn_v0, "小", (0 == st->vol), UI_COL_TEAL);
    btn_set_state(s_btn_v1, "中", (1 == st->vol), UI_COL_TEAL);
    btn_set_state(s_btn_v2, "大", (2 == st->vol), UI_COL_TEAL);

    if (st->noise_on && st->noise_blocked) {
        btn_set_state(s_btn_noise, "白噪音 开", true, UI_COL_AMBER);
        lv_label_set_text(s_lbl_noise_st, "音频被占用");
    } else if (st->noise_on) {
        btn_set_state(s_btn_noise, "白噪音 开", true, UI_COL_TEAL);
        lv_label_set_text(s_lbl_noise_st, "播放中");
    } else {
        /* 波 2b：文本随态"开/关"（原恒"开"仅色变，暗光下不可读）；
         * 关态走 btn_set_state 的描边灰底，与播放中的青底区分 */
        btn_set_state(s_btn_noise, "白噪音 关", false, UI_COL_TEAL);
        lv_label_set_text(s_lbl_noise_st, "已停");
    }

    /* 睡前模式：设置态 / 运行态两套控件切换 */
    if (SLP_ST_SLEEP == st->st) {
        lv_obj_add_flag(s_btn_m30, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_btn_m60, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_btn_m90, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_btn_sleep_start, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(s_box_sleep_run, LV_OBJ_FLAG_HIDDEN);

        seg_clock_show(&s_clk_run, (int)(st->sleep_remain_s / 60u),
                       (int)(st->sleep_remain_s % 60u), blink);
    } else {
        lv_obj_remove_flag(s_btn_m30, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(s_btn_m60, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(s_btn_m90, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(s_btn_sleep_start, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_box_sleep_run, LV_OBJ_FLAG_HIDDEN);

        btn_set_state(s_btn_m30, "30 分", (30 == s_sel_min), UI_COL_PRIMARY);
        btn_set_state(s_btn_m60, "60 分", (60 == s_sel_min), UI_COL_PRIMARY);
        btn_set_state(s_btn_m90, "90 分", (90 == s_sel_min), UI_COL_PRIMARY);
    }

    /* 闹钟：设置值（编辑副本）+ 开关态 */
    seg_clock_show(&s_clk_alarm, s_set_h, s_set_m, true);
    btn_set_state(s_btn_alarm_en, st->alarm_en ? "已开" : "已关", st->alarm_en, UI_COL_TEAL);

    if (SLP_ST_ALARM_RING == st->st) {
        lv_label_set_text(s_lbl_alarm_st, "响铃中");
    } else if (SLP_ST_ALARM_RAMP == st->st) {
        lv_label_set_text(s_lbl_alarm_st, "渐亮中");
    } else if (!st->time_ok) {
        lv_label_set_text(s_lbl_alarm_st, "时间未同步");
    } else if (st->alarm_en) {
        snprintf(buf, sizeof(buf), "距响铃 %u 时 %u 分", (unsigned)(st->alarm_in_s / 3600u),
                 (unsigned)((st->alarm_in_s % 3600u) / 60u));
        lv_label_set_text(s_lbl_alarm_st, buf);
    } else {
        lv_label_set_text(s_lbl_alarm_st, "已关闭");
    }

    /* 响铃弹层：动态建/删（页面隐藏时也安全，对象都挂 s_root） */
    if (SLP_ST_ALARM_RING == st->st && NULL == s_overlay) {
        overlay_build(st);
    } else if (SLP_ST_ALARM_RING != st->st && NULL != s_overlay) {
        lv_obj_del(s_overlay);
        s_overlay = NULL;
    }
    if (NULL != s_overlay) {
        /* 响铃弹层呼吸闪烁（明暗交替提示有铃在响） */
        lv_obj_set_style_bg_opa(s_overlay, blink ? LV_OPA_COVER : LV_OPA_70, 0);
    }

    /* 底部状态行 */
    if (SLP_ST_SLEEP == st->st) {
        lv_label_set_text(s_lbl_status, "睡前模式 · 触摸亮屏，按继续睡回息屏");
    } else if (SLP_ST_ALARM_RAMP == st->st) {
        lv_label_set_text(s_lbl_status, "闹钟渐亮中（10 分钟爬到最亮）");
    } else if (SLP_ST_ALARM_RING == st->st) {
        lv_label_set_text(s_lbl_status, "起床啦！点按任意处停止");
    } else if (st->noise_on) {
        lv_label_set_text(s_lbl_status, "白噪音播放中（页面可切走，声音不停）");
    } else {
        lv_label_set_text(s_lbl_status, "选择声音与时长；睡前模式到点自动停");
    }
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

static void rain_cb(lv_event_t *e)
{
    (void)e;
    sleepbox_set_noise_type(SLP_NOISE_RAIN);
}

static void fan_cb(lv_event_t *e)
{
    (void)e;
    sleepbox_set_noise_type(SLP_NOISE_FAN);
}

static void vol_cb(lv_event_t *e)
{
    lv_obj_t *btn = lv_event_get_target(e);

    if (s_btn_v0 == btn) {
        sleepbox_set_vol(0);
    } else if (s_btn_v1 == btn) {
        sleepbox_set_vol(1);
    } else if (s_btn_v2 == btn) {
        sleepbox_set_vol(2);
    }
}

static void noise_toggle_cb(lv_event_t *e)
{
    (void)e;
    SLP_STATUS_T st;

    if (!sleepbox_status(&st)) {
        return;
    }
    if (st.noise_on) {
        sleepbox_noise_stop();
    } else {
        sleepbox_noise_start(st.noise_type);
    }
}

static void min_cb(lv_event_t *e)
{
    lv_obj_t *btn = lv_event_get_target(e);

    if (s_btn_m30 == btn) {
        s_sel_min = 30;
    } else if (s_btn_m60 == btn) {
        s_sel_min = 60;
    } else if (s_btn_m90 == btn) {
        s_sel_min = 90;
    }
}

static void sleep_start_cb(lv_event_t *e)
{
    (void)e;
    sleepbox_sleep_start(s_sel_min); /* 白噪音 + 倒计时 + 立即息屏 */
}

static void sleep_cont_cb(lv_event_t *e)
{
    (void)e;
    sleepbox_sleep_continue();
}

static void sleep_end_cb(lv_event_t *e)
{
    (void)e;
    sleepbox_sleep_end();
}

/* 用编辑副本作为当前设置值写回（保持使能态不变）；每次步进/开关都落 KV */
static void alarm_apply(bool en)
{
    sleepbox_set_alarm(s_set_h, s_set_m, en);
}

static void alarm_en_cb(lv_event_t *e)
{
    (void)e;
    SLP_STATUS_T st;

    if (!sleepbox_status(&st)) {
        return;
    }
    alarm_apply(!st.alarm_en);
}

static void alarm_h_cb(lv_event_t *e)
{
    lv_obj_t *btn = lv_event_get_target(e);
    SLP_STATUS_T st;

    s_set_h = (uint8_t)((s_set_h + (s_btn_h_inc == btn ? 1 : 23)) % 24);
    alarm_apply(sleepbox_status(&st) ? st.alarm_en : false);
}

static void alarm_m_cb(lv_event_t *e)
{
    lv_obj_t *btn = lv_event_get_target(e);
    SLP_STATUS_T st;

    if (s_btn_m_inc == btn) {
        s_set_m = (uint8_t)((s_set_m + 5) % 60);
    } else {
        s_set_m = (uint8_t)((s_set_m + 55) % 60);
    }
    alarm_apply(sleepbox_status(&st) ? st.alarm_en : false);
}

/* ---------- 定时器 ---------- */

static void timer_cb(lv_timer_t *t)
{
    SLP_STATUS_T st;
    (void)t;

    if (NULL == s_root) {
        return;
    }
    if (!s_visible) {
        return; /* 页面隐藏：UI 刷新停（声音/闹钟在数据层照常） */
    }

    s_tick++;

    /* 睡前模式 60s 无操作自动回息屏（只在页面可见时；防在别的页摸黑） */
    if (sleepbox_status(&st)) {
        if (SLP_ST_SLEEP == st.st && lv_display_get_inactive_time(NULL) >= 60000) {
            sleepbox_sleep_continue();
        }
        refresh(&st);
    }
}

/* ---------- 页面构建 ---------- */

void ui_sleep_create(lv_obj_t *parent)
{
    (void)sleepbox_init(); /* 幂等：线程/铃声/缓冲在这里拉起 */

    s_root = lv_obj_create(parent);
    lv_obj_remove_style_all(s_root);
    lv_obj_set_pos(s_root, 0, 0);
    lv_obj_set_size(s_root, SLEEP_ROOT_W, SLEEP_ROOT_H);
    lv_obj_clear_flag(s_root, LV_OBJ_FLAG_SCROLLABLE);

    /* 标题行（波 2b：返回钮 24 高 → 40） */
    {
        lv_obj_t *lbl = label_new(s_root, "睡眠盒", UI_COL_TEXT_HI);

        lv_obj_set_pos(lbl, 8, 12);
    }
    btn_new(s_root, 262, 0, 50, 40, "返回", UI_COL_BORDER, back_btn_cb);

    /* 白噪音行：类型 + 音量三档等宽大钮（波 2b：26 高 → 40） */
    {
        lv_obj_t *lbl = label_new(s_root, "白噪音", UI_COL_TEXT_HI);

        lv_obj_set_pos(lbl, 8, 48);
    }
    s_btn_rain = btn_new(s_root, 8, 68, 64, 40, "雨声", UI_COL_PRIMARY, rain_cb);
    s_btn_fan = btn_new(s_root, 76, 68, 88, 40, "风扇声", UI_COL_PRIMARY, fan_cb);
    s_btn_v0 = btn_new(s_root, 168, 68, 44, 40, "小", UI_COL_TEAL, vol_cb);
    s_btn_v1 = btn_new(s_root, 216, 68, 44, 40, "中", UI_COL_TEAL, vol_cb);
    s_btn_v2 = btn_new(s_root, 264, 68, 44, 40, "大", UI_COL_TEAL, vol_cb);

    s_btn_noise = btn_new(s_root, 8, 112, 120, 40, "白噪音 关", UI_COL_TEAL, noise_toggle_cb);
    s_lbl_noise_st = label_new(s_root, "已停", UI_COL_TEXT_MID);
    lv_obj_set_pos(s_lbl_noise_st, 136, 124);

    /* 睡前模式区（波 2b：时长钮 28 高 → 40，三档等宽） */
    {
        lv_obj_t *lbl = label_new(s_root, "睡前模式", UI_COL_TEXT_HI);

        lv_obj_set_pos(lbl, 8, 160);
    }
    s_btn_m30 = btn_new(s_root, 8, 182, 96, 40, "30 分", UI_COL_PRIMARY, min_cb);
    s_btn_m60 = btn_new(s_root, 112, 182, 96, 40, "60 分", UI_COL_PRIMARY, min_cb);
    s_btn_m90 = btn_new(s_root, 216, 182, 96, 40, "90 分", UI_COL_PRIMARY, min_cb);
    s_btn_sleep_start = btn_new(s_root, 8, 226, 304, 40, "开始睡眠", UI_COL_TEAL, sleep_start_cb);

    /* 运行态容器：剩余 seg + 继续睡/结束（与开始睡眠同区切换） */
    s_box_sleep_run = lv_obj_create(s_root);
    lv_obj_remove_style_all(s_box_sleep_run);
    lv_obj_set_pos(s_box_sleep_run, 0, 226);
    lv_obj_set_size(s_box_sleep_run, 320, 44);
    lv_obj_clear_flag(s_box_sleep_run, LV_OBJ_FLAG_CLICKABLE);
    seg_clock_new(s_box_sleep_run, &s_clk_run, 52, 0, 22, 44, 4, 8, UI_COL_ACCENT);
    {
        lv_obj_t *lbl = label_new(s_box_sleep_run, "剩余", UI_COL_TEXT_MID);

        lv_obj_set_pos(lbl, 8, 14);
    }
    s_btn_cont = btn_new(s_box_sleep_run, 168, 2, 70, 40, "继续睡", UI_COL_TEAL, sleep_cont_cb);
    s_btn_end = btn_new(s_box_sleep_run, 242, 2, 70, 40, "结束", UI_COL_DANGER, sleep_end_cb);
    lv_obj_add_flag(s_box_sleep_run, LV_OBJ_FLAG_HIDDEN);

    /* 闹钟区（波 2b：步进改两列大钮——左列时/右列分，各 -/+ 两行 40 高） */
    {
        lv_obj_t *lbl = label_new(s_root, "闹钟", UI_COL_TEXT_HI);

        lv_obj_set_pos(lbl, 8, 274);
    }
    seg_clock_new(s_root, &s_clk_alarm, 8, 294, 22, 44, 4, 8, 0xfbbf24);
    s_btn_alarm_en = btn_new(s_root, 132, 294, 80, 40, "已关", UI_COL_BORDER, alarm_en_cb);
    s_lbl_alarm_st = label_new(s_root, "已关闭", UI_COL_TEXT_MID);
    lv_obj_set_pos(s_lbl_alarm_st, 8, 344);
    lv_obj_set_width(s_lbl_alarm_st, 210);
    lv_label_set_long_mode(s_lbl_alarm_st, LV_LABEL_LONG_DOT);

    s_btn_h_dec = btn_new(s_root, 224, 294, 42, 40, "时-", UI_COL_BORDER, alarm_h_cb);
    s_btn_m_dec = btn_new(s_root, 270, 294, 42, 40, "分-", UI_COL_BORDER, alarm_m_cb);
    s_btn_h_inc = btn_new(s_root, 224, 338, 42, 40, "时+", UI_COL_BORDER, alarm_h_cb);
    s_btn_m_inc = btn_new(s_root, 270, 338, 42, 40, "分+", UI_COL_BORDER, alarm_m_cb);

    /* 底部状态行 */
    s_lbl_status = label_new(s_root, "选择声音与时长；睡前模式到点自动停", UI_COL_TEXT_LO);
    lv_obj_set_pos(s_lbl_status, 8, 390);
    lv_obj_set_width(s_lbl_status, 304);
    lv_label_set_long_mode(s_lbl_status, LV_LABEL_LONG_DOT);

    /* 编辑副本从持久化设置初始化 */
    {
        SLP_STATUS_T st;

        if (sleepbox_status(&st)) {
            s_set_h = st.alarm_h;
            s_set_m = st.alarm_m;
        }
    }

    s_timer = lv_timer_create(timer_cb, 250, NULL);

    PR_NOTICE("SLEEP page ready");
}

void ui_sleep_on_show(void)
{
    s_visible = true;
}

void ui_sleep_on_hide(void)
{
    s_visible = false;
    /* 不停白噪音/闹钟：声音属于数据层；亮度交还 ui_power（页面切走即正常亮屏） */
}

void ui_sleep_destroy(void)
{
    if (NULL != s_timer) {
        lv_timer_del(s_timer);
        s_timer = NULL;
    }
    if (NULL != s_root) {
        lv_obj_del(s_root); /* 连带回收弹层与全部子对象 */
        s_root = NULL;
    }
    s_lbl_status = NULL;
    s_lbl_noise_st = NULL;
    s_lbl_alarm_st = NULL;
    s_btn_rain = NULL;
    s_btn_fan = NULL;
    s_btn_v0 = NULL;
    s_btn_v1 = NULL;
    s_btn_v2 = NULL;
    s_btn_noise = NULL;
    s_btn_m30 = NULL;
    s_btn_m60 = NULL;
    s_btn_m90 = NULL;
    s_btn_sleep_start = NULL;
    s_btn_cont = NULL;
    s_btn_end = NULL;
    s_btn_alarm_en = NULL;
    s_btn_h_dec = NULL;
    s_btn_h_inc = NULL;
    s_btn_m_dec = NULL;
    s_btn_m_inc = NULL;
    s_overlay = NULL;
    memset(&s_clk_run, 0, sizeof(s_clk_run));
    memset(&s_clk_alarm, 0, sizeof(s_clk_alarm));
    s_visible = false;
    s_tick = 0;

    sleepbox_deinit_audio(); /* 停白噪音（128KB chunk 归属模块进程级、不 free，
                              * 见 sleepbox.h——线程安全正解）；闹钟照常（无人值守） */

    PR_NOTICE("SLEEP page destroyed");
}

bool ui_sleep_visible(void)
{
    return s_visible;
}
