/**
 * @file ui_sleep.c
 * @brief 睡眠盒页面实现：白噪音 / 睡前模式 / 渐亮闹钟
 *
 * 布局（shell body 320x332，r6 重排）：1 白噪音开关行（标签+状态字+开关钮
 * 96x40）/ 2 音源与音量行 / 3 区标题"睡前模式" / 4 时长三档 / 5 开始睡眠
 * （本页唯一 PRIMARY）/ 6 闹钟开关行（标签+HH:MM 七段+开关钮 96x40）/
 * 7 时±分±步进行。运行态（睡前倒计时/渐亮）隐 3/4/5，改显"剩余/渐亮"
 * 标签 + 剩余七段 + "结束/继续睡"。闹钟动态状态（响铃/渐亮/未对时/距响铃）
 * 写页壳底部状态行（优先级取第一条命中，文案色都没变不重复 set）。
 * 响铃时由 250ms timer 检测状态自动建"起床啦"全页弹层：上半屏点按=停止，
 * 下部两钮"起床"（停止）/ "再睡 5 分钟"（贪睡，5 分钟后重新渐亮+响铃）；
 * 弹层另有"白噪音开了 X 小时 Y 分"一行（睡前会话时长，诚实口径，未对时/
 * 无会话不显示）。
 *
 * M3.2 设计系统迁移（docs/design_system_v2.md §4.1 仪表型模板）：
 * - 骨架：ui_ds_page_shell(BACK_LAUNCHER)——标题/返回键/底部状态行组件拥有；
 * - 按钮：全部 ui_ds_btn_at（类型/音量三档等宽/开关/时长三档/开始/继续睡/
 *   结束/闹钟开关/时±分±），btn_new/btn_set_state 手写态机删除，选中态经
 *   ui_ds_btn_set_style（本页有 PRIMARY 主操作，单选组 on=SECONDARY/off=GHOST，
 *   见 ui_ds.h 色彩纪律；开关"开"=SUCCESS 运行中、"被占用"=WARN 忙碌警示）；
 * - 仪表主体：剩余/闹钟两组 7 段管保留手写，色值全为 ui_theme 令牌（闹钟
 *   黄 0xfbbf24 收编 UI_COL_WARN）；
 * - "起床啦"弹层保留手写（transform pivot 居中修复保留），挂 shell 页根
 *   （ui_ds_page_root，与 modal 同层规矩），色值收编 UI_COL_ALARM_BG/
 *   ALARM_TEXT 令牌；
 * - 闹钟动态状态迁页壳状态行（优先级 + 文案/色缓存，语义色随态）。
 *
 * 保留的既有成果（一条不丢）：
 * - ui_notify 闹钟全局事件在 sleepbox.c 数据层（波 1），本页不碰；
 * - 页面隐藏不停声音（声音属于数据层，亮度交还 ui_power 状态机）；
 * - 睡前模式 60s 无操作自动"继续睡"只在页面可见时生效；
 * - 闹钟编辑副本+每次步进落 KV、呼吸闪烁。
 *
 * 床头场景闭环（v0.12.1）：
 * - 弹层两区（贪睡）：上半屏点按仍=停止（弹层底即热区），"起床/再睡 5 分钟"
 *   两钮显式分流；贪睡请求 sleepbox_alarm_snooze()（数据层重进 RAMP，亮度
 *   从 0 重新爬，白噪音不恢复）。
 * - 渐亮期（含贪睡）复用"剩余"运行容器：seg 显示距响铃秒（alarm_in_s，
 *   600 内），标签切"渐亮"，配"结束"钮可中途取消（sleep_end 线程侧本就
 *   支持 RAMP）——贪睡误点有退路。
 * - 贪睡不弹 ui_notify 事件：用户在睡眠页看得见（状态行"贪睡渐亮中"）。
 *
 * 线程约定：本文件全在 LVGL 线程；白噪音/闹钟在 sleepbox.c 工作线程，UI 定时
 * 器只读快照 + 置请求标志。
 */

#include "ui_sleep.h"
#include "ui_font.h"
#include "ui_app.h"
#include "ui_theme.h" /* 设计令牌 */
#include "ui_ds.h"    /* M3.2：设计系统组件库 */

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

/* 注：本页两个 7 段管颜色固定（剩余=ACCENT 蓝 / 闹钟=WARN 黄），无变色接口；
 * 需要变色带同值短路的 ui_kitchen 版，见 ui_kitchen.c */

/* ---------- 页面状态（body 内坐标，r6 重排：开关行/单选行/主操作） ---------- */

#define SUI_STATUS0     "选择声音与时长；睡前模式到点自动停" /* 页壳状态行默认 */
#define SUI_NOISE_ROW_X 12   /* 1 白噪音开关行容器 (12,0) 296x48 */
#define SUI_NOISE_ROW_Y 0
#define SUI_SRC_Y       56   /* 2 音源与音量行 */
#define SUI_SLEEP_LBL_Y 108  /* 3 "睡前模式"区标题 */
#define SUI_MIN_BTN_Y   132  /* 4 时长三档行 */
#define SUI_START_Y     178  /* 5 开始睡眠；运行态=结束/继续睡 */
#define SUI_ALARM_ROW_Y 230  /* 6 闹钟开关行容器 (12,230) 296x48 */
#define SUI_STEP_Y      285  /* 7 闹钟步进行：时- 时+ 分- 分+ */
#define SUI_RUN_TAG_Y   102  /* 运行标签（body 内，运行态显示） */
#define SUI_RUN_CLK_Y   122  /* 运行七段容器 (0,122) 320x48 */

static ui_ds_page_t *s_pg = NULL;
static lv_obj_t *s_lbl_noise_st = NULL; /* 白噪音行状态字（status_line） */

/* 页壳状态行缓存（r6：闹钟动态状态迁入；文案+色都没变不重复 set） */
static char s_pg_st_txt[48] = "";
static ui_ds_st_t s_pg_st_st = UI_DS_ST_DIM;
static bool s_pg_st_init = false;

/* 白噪音 */
static lv_obj_t *s_row_noise = NULL; /* 白噪音开关行容器 */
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
static lv_obj_t *s_lbl_run_tag = NULL; /* 运行标签（"剩余"/"渐亮"随态切换） */
static lv_obj_t *s_box_run_clk = NULL; /* 运行七段容器 (0,122) 320x48 */
static SEG_CLOCK_T s_clk_run;
static lv_obj_t *s_btn_cont = NULL;
static lv_obj_t *s_btn_end = NULL;
static uint32_t s_sel_min = 30; /* 选中的睡前时长 */

/* 闹钟 */
static lv_obj_t *s_row_alarm = NULL; /* 闹钟开关行容器（内含七段管） */
static lv_obj_t *s_btn_alarm_en = NULL;
static SEG_CLOCK_T s_clk_alarm;
static lv_obj_t *s_btn_h_dec = NULL;
static lv_obj_t *s_btn_h_inc = NULL;
static lv_obj_t *s_btn_m_dec = NULL;
static lv_obj_t *s_btn_m_inc = NULL;
static uint8_t s_set_h = 7; /* 编辑副本（确定时机见 SET 说明） */
static uint8_t s_set_m = 30;

/* 响铃弹层（动态建/删，挂 shell 页根） */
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

/* 单选组双态（M3.2 组件化形态；r6 色彩纪律）：本页有 PRIMARY 主操作按钮，
 * 选中 = SECONDARY 石板灰实心，未选 = GHOST 描边（ui_ds.h 色彩纪律补则） */
static void btn_pick_state(lv_obj_t *btn, bool on)
{
    ui_ds_btn_set_style(btn, on ? UI_DS_BTN_SECONDARY : UI_DS_BTN_GHOST);
}

/* ---------- 响铃弹层（保留手写：transform pivot 居中修复） ---------- */

static void overlay_click_cb(lv_event_t *e)
{
    (void)e;
    sleepbox_alarm_stop(); /* 上半屏任意触摸停止：线程停铃、释放亮度 */
}

/* 弹层按钮回调（ui_ds 组件签名 void(*)(void*)）：LVGL v9 事件默认不冒泡，
 * 按钮点击不会触发弹层底的 overlay_click_cb——两区语义由此成立 */
static void overlay_stop_btn_cb(void *user_data)
{
    (void)user_data;
    sleepbox_alarm_stop();
}

static void overlay_snooze_btn_cb(void *user_data)
{
    (void)user_data;
    sleepbox_alarm_snooze(); /* 再睡 5 分钟：停铃重进渐亮（数据层） */
}

static void overlay_build(const SLP_STATUS_T *st)
{
    lv_obj_t *lbl;
    char buf[64];
    lv_obj_t *root = ui_ds_page_root(s_pg);

    s_overlay = lv_obj_create(root);
    lv_obj_remove_style_all(s_overlay);
    lv_obj_set_pos(s_overlay, 0, 0);
    lv_obj_set_size(s_overlay, 320, 412);
    lv_obj_set_style_bg_color(s_overlay, lv_color_hex(UI_COL_ALARM_BG), 0);
    lv_obj_set_style_bg_opa(s_overlay, LV_OPA_COVER, 0);
    lv_obj_add_flag(s_overlay, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_overlay, overlay_click_cb, LV_EVENT_CLICKED, NULL);

    /* "起床啦"大字：16px 点阵 3x 缩放（48px 视觉，锯齿可接受——闹钟场景） */
    lbl = label_new(s_overlay, "起床啦", UI_COL_ALARM_TEXT);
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
    lbl = label_new(s_overlay, buf, UI_COL_BTN_TEXT);
    lv_obj_align(lbl, LV_ALIGN_CENTER, 0, -10);

    /* 睡前会话时长（床头闭环）：诚实口径"白噪音开了多久"（非生理睡眠）；
     * 未对时/无会话/时钟异常不出数（sess_valid=false 整行隐藏） */
    if (st->sess_valid) {
        snprintf(buf, sizeof(buf), "白噪音开了 %u 小时 %u 分",
                 (unsigned)(st->sess_min / 60u), (unsigned)(st->sess_min % 60u));
        lbl = label_new(s_overlay, buf, UI_COL_TEXT_MID);
        lv_obj_align(lbl, LV_ALIGN_CENTER, 0, 40);
    }

    /* 两区提示：上半屏（按钮以上）点按=停止，按钮显式分流贪睡 */
    lbl = label_new(s_overlay, "点上半屏停止", UI_COL_TEXT_MID);
    lv_obj_align(lbl, LV_ALIGN_CENTER, 0, 92);

    /* 下部两钮：起床（主操作，绿） / 再睡 5 分钟（贪睡，深青次操作） */
    ui_ds_btn_at(s_overlay, 16, 330, 136, "起床", UI_DS_BTN_SUCCESS, overlay_stop_btn_cb);
    ui_ds_btn_at(s_overlay, 168, 330, 136, "再睡 5 分钟", UI_DS_BTN_TEAL,
                 overlay_snooze_btn_cb);
}

/* ---------- 刷新 ---------- */

static void refresh(const SLP_STATUS_T *st)
{
    bool blink = (0 != (s_tick & 0x1));
    char buf[48];

    /* 白噪音类型/音量单选组：本页有 PRIMARY 主操作，选中=SECONDARY / 未选=GHOST */
    btn_pick_state(s_btn_rain, SLP_NOISE_RAIN == st->noise_type);
    btn_pick_state(s_btn_fan, SLP_NOISE_FAN == st->noise_type);
    btn_pick_state(s_btn_v0, 0 == st->vol);
    btn_pick_state(s_btn_v1, 1 == st->vol);
    btn_pick_state(s_btn_v2, 2 == st->vol);

    if (st->noise_on && st->noise_blocked) {
        /* 波 2b：文本随态"开/关"（原恒"开"仅色变，暗光下不可读）；
         * 被占用=WARN 忙碌警示，与播放中的 SUCCESS 绿区分 */
        ui_ds_btn_set_text(s_btn_noise, "开");
        ui_ds_btn_set_style(s_btn_noise, UI_DS_BTN_WARN);
        ui_ds_status_line_set(s_lbl_noise_st, "音频被占用", UI_DS_ST_WARN);
    } else if (st->noise_on) {
        ui_ds_btn_set_text(s_btn_noise, "开");
        ui_ds_btn_set_style(s_btn_noise, UI_DS_BTN_SUCCESS);
        ui_ds_status_line_set(s_lbl_noise_st, "播放中", UI_DS_ST_OK);
    } else {
        ui_ds_btn_set_text(s_btn_noise, "关");
        ui_ds_btn_set_style(s_btn_noise, UI_DS_BTN_SECONDARY);
        ui_ds_status_line_set(s_lbl_noise_st, "已停", UI_DS_ST_INFO);
    }

    /* 睡前模式：设置态 / 运行态两套控件切换（r6：运行件散布 body，分别显隐）。
     * 床头闭环：渐亮期（原闹钟渐亮或贪睡，SLP_ST_ALARM_RAMP）复用运行件
     * ——seg 显示距响铃秒（alarm_in_s <=600），标签切"渐亮"，"结束"钮可中途
     * 取消（sleep_end 线程侧本就支持 RAMP，亮度交还状态机） */
    if (SLP_ST_SLEEP == st->st || SLP_ST_ALARM_RAMP == st->st) {
        bool is_sleep = (SLP_ST_SLEEP == st->st);
        uint32_t rem_s = is_sleep ? st->sleep_remain_s : st->alarm_in_s;

        lv_obj_add_flag(s_btn_m30, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_btn_m60, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_btn_m90, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_btn_sleep_start, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(s_lbl_run_tag, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(s_box_run_clk, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(s_btn_end, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(s_btn_cont, LV_OBJ_FLAG_HIDDEN);

        ui_ds_status_line_set(s_lbl_run_tag, is_sleep ? "剩余" : "渐亮", UI_DS_ST_INFO);
        seg_clock_show(&s_clk_run, (int)(rem_s / 60u), (int)(rem_s % 60u), blink);
    } else {
        lv_obj_remove_flag(s_btn_m30, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(s_btn_m60, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(s_btn_m90, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(s_btn_sleep_start, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_lbl_run_tag, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_box_run_clk, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_btn_end, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_btn_cont, LV_OBJ_FLAG_HIDDEN);

        btn_pick_state(s_btn_m30, 30 == s_sel_min);
        btn_pick_state(s_btn_m60, 60 == s_sel_min);
        btn_pick_state(s_btn_m90, 90 == s_sel_min);
    }

    /* 闹钟：设置值（编辑副本）+ 开关态（"开"=SUCCESS 激活强调） */
    seg_clock_show(&s_clk_alarm, s_set_h, s_set_m, true);
    ui_ds_btn_set_text(s_btn_alarm_en, st->alarm_en ? "开" : "关");
    ui_ds_btn_set_style(s_btn_alarm_en, st->alarm_en ? UI_DS_BTN_SUCCESS
                                                     : UI_DS_BTN_SECONDARY);

    /* 响铃弹层：动态建/删（挂 shell 页根，页面隐藏时也安全） */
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

    /* 页壳状态行（r6：闹钟状态字迁入）：优先级取第一条命中；文案+色都没变
     * 不重复 set（缓存上次文案和颜色） */
    {
        const char *pg_txt = NULL;
        ui_ds_st_t pg_st = UI_DS_ST_DIM;

        if (SLP_ST_ALARM_RING == st->st) {
            pg_txt = "响铃中";
            pg_st = UI_DS_ST_ERR;
        } else if (SLP_ST_ALARM_RAMP == st->st) {
            /* 床头闭环：贪睡重进的渐亮单独点名（不弹全局事件，本页可见即可） */
            pg_txt = st->snooze ? "贪睡渐亮中" : "渐亮中";
            pg_st = UI_DS_ST_WARN;
        } else if (!st->time_ok) {
            pg_txt = "时间未同步，闹钟不会响";
            pg_st = UI_DS_ST_WARN;
        } else if (st->alarm_en) {
            snprintf(buf, sizeof(buf), "距响铃 %u 时 %u 分",
                     (unsigned)(st->alarm_in_s / 3600u),
                     (unsigned)((st->alarm_in_s % 3600u) / 60u));
            pg_txt = buf;
            pg_st = UI_DS_ST_INFO;
        } else {
            pg_txt = SUI_STATUS0;
            pg_st = UI_DS_ST_DIM;
        }
        if (!s_pg_st_init || s_pg_st_st != pg_st || 0 != strcmp(s_pg_st_txt, pg_txt)) {
            ui_ds_page_status(s_pg, pg_txt, pg_st);
            snprintf(s_pg_st_txt, sizeof(s_pg_st_txt), "%s", pg_txt);
            s_pg_st_st = pg_st;
            s_pg_st_init = true;
        }
    }
    (void)blink;
}

/* ---------- 事件（组件回调签名 void(*)(void*)，user_data 编码档位/方向） ---------- */

static void rain_cb(void *user_data)
{
    (void)user_data;
    sleepbox_set_noise_type(SLP_NOISE_RAIN);
}

static void fan_cb(void *user_data)
{
    (void)user_data;
    sleepbox_set_noise_type(SLP_NOISE_FAN);
}

static void vol_cb(void *user_data)
{
    sleepbox_set_vol((int)(intptr_t)user_data); /* 0/1/2 档 */
}

static void noise_toggle_cb(void *user_data)
{
    SLP_STATUS_T st;
    (void)user_data;

    if (!sleepbox_status(&st)) {
        return;
    }
    if (st.noise_on) {
        sleepbox_noise_stop();
    } else {
        sleepbox_noise_start(st.noise_type);
    }
}

static void min_cb(void *user_data)
{
    s_sel_min = (uint32_t)(intptr_t)user_data; /* 30/60/90 分 */
}

static void sleep_start_cb(void *user_data)
{
    (void)user_data;
    sleepbox_sleep_start(s_sel_min); /* 白噪音 + 倒计时 + 立即息屏 */
}

static void sleep_cont_cb(void *user_data)
{
    (void)user_data;
    sleepbox_sleep_continue();
}

static void sleep_end_cb(void *user_data)
{
    (void)user_data;
    sleepbox_sleep_end();
}

/* 用编辑副本作为当前设置值写回（保持使能态不变）；每次步进/开关都落 KV */
static void alarm_apply(bool en)
{
    sleepbox_set_alarm(s_set_h, s_set_m, en);
}

static void alarm_en_cb(void *user_data)
{
    SLP_STATUS_T st;
    (void)user_data;

    if (!sleepbox_status(&st)) {
        return;
    }
    alarm_apply(!st.alarm_en);
}

static void alarm_h_cb(void *user_data)
{
    SLP_STATUS_T st;
    bool inc = (0 != (intptr_t)user_data);

    s_set_h = (uint8_t)((s_set_h + (inc ? 1 : 23)) % 24);
    alarm_apply(sleepbox_status(&st) ? st.alarm_en : false);
}

static void alarm_m_cb(void *user_data)
{
    SLP_STATUS_T st;
    bool inc = (0 != (intptr_t)user_data);

    if (inc) {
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

    if (NULL == s_pg) {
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
    ui_ds_page_cfg_t pcfg = {0};
    lv_obj_t *body = NULL;
    lv_obj_t *lbl = NULL;

    (void)sleepbox_init(); /* 幂等：线程/铃声/缓冲在这里拉起 */

    /* 页骨架：底部状态行由 shell 拥有（闹钟动态状态也写这行，见 refresh） */
    pcfg.title = "睡眠盒";
    pcfg.back = UI_DS_BACK_LAUNCHER;
    pcfg.status0 = SUI_STATUS0;
    s_pg = ui_ds_page_shell(parent, &pcfg);
    body = ui_ds_page_body(s_pg);

    /* 1 白噪音开关行：透明容器 (12,0) 296x48（蓝牙页开关行同款布局） */
    s_row_noise = lv_obj_create(body);
    lv_obj_remove_style_all(s_row_noise);
    lv_obj_set_pos(s_row_noise, SUI_NOISE_ROW_X, SUI_NOISE_ROW_Y);
    lv_obj_set_size(s_row_noise, 296, 48);
    lv_obj_remove_flag(s_row_noise, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(s_row_noise, LV_OBJ_FLAG_CLICKABLE);
    lbl = ui_ds_status_line(s_row_noise, 0, 16, 88, "白噪音", UI_DS_ST_INFO);
    if (NULL != lbl) {
        lv_obj_set_style_text_color(lbl, lv_color_hex(UI_COL_TEXT_MID), 0);
    }
    s_lbl_noise_st = ui_ds_status_line(s_row_noise, 64, 16, 128, "已停", UI_DS_ST_INFO);
    s_btn_noise = ui_ds_btn_at(s_row_noise, 200, 4, 96, "关", UI_DS_BTN_SECONDARY,
                               noise_toggle_cb);

    /* 2 音源与音量行（选中态由 create 末尾快照 + 250ms 定时器接管） */
    s_btn_rain = ui_ds_btn_at(body, 12, SUI_SRC_Y, 72, "雨声", UI_DS_BTN_GHOST, rain_cb);
    s_btn_fan = ui_ds_btn_at(body, 88, SUI_SRC_Y, 72, "风扇声", UI_DS_BTN_GHOST, fan_cb);
    /* 音量三档等宽大钮（44x40） */
    s_btn_v0 = ui_ds_btn_at(body, 168, SUI_SRC_Y, 44, "小", UI_DS_BTN_GHOST, vol_cb);
    lv_obj_set_user_data(s_btn_v0, (void *)(intptr_t)0);
    s_btn_v1 = ui_ds_btn_at(body, 216, SUI_SRC_Y, 44, "中", UI_DS_BTN_GHOST, vol_cb);
    lv_obj_set_user_data(s_btn_v1, (void *)(intptr_t)1);
    s_btn_v2 = ui_ds_btn_at(body, 264, SUI_SRC_Y, 44, "大", UI_DS_BTN_GHOST, vol_cb);
    lv_obj_set_user_data(s_btn_v2, (void *)(intptr_t)2);

    /* 3 区标题"睡前模式" */
    lbl = ui_ds_status_line(body, 12, SUI_SLEEP_LBL_Y, 296, "睡前模式", UI_DS_ST_INFO);
    if (NULL != lbl) {
        lv_obj_set_style_text_color(lbl, lv_color_hex(UI_COL_TEXT_HI), 0);
    }

    /* 4 时长三档（默认 30 分选中，首帧即正确） */
    s_btn_m30 = ui_ds_btn_at(body, 12, SUI_MIN_BTN_Y, 92, "30 分", UI_DS_BTN_SECONDARY,
                             min_cb);
    lv_obj_set_user_data(s_btn_m30, (void *)(intptr_t)30);
    s_btn_m60 = ui_ds_btn_at(body, 114, SUI_MIN_BTN_Y, 92, "60 分", UI_DS_BTN_GHOST,
                             min_cb);
    lv_obj_set_user_data(s_btn_m60, (void *)(intptr_t)60);
    s_btn_m90 = ui_ds_btn_at(body, 216, SUI_MIN_BTN_Y, 92, "90 分", UI_DS_BTN_GHOST,
                             min_cb);
    lv_obj_set_user_data(s_btn_m90, (void *)(intptr_t)90);

    /* 5 开始睡眠 = 本页唯一 PRIMARY 主操作 */
    s_btn_sleep_start = ui_ds_btn_at(body, 12, SUI_START_Y, 296, "开始睡眠",
                                     UI_DS_BTN_PRIMARY, sleep_start_cb);

    /* 6 闹钟开关行：透明容器 (12,230) 296x48，七段管建在行内 (64,2) */
    s_row_alarm = lv_obj_create(body);
    lv_obj_remove_style_all(s_row_alarm);
    lv_obj_set_pos(s_row_alarm, 12, SUI_ALARM_ROW_Y);
    lv_obj_set_size(s_row_alarm, 296, 48);
    lv_obj_remove_flag(s_row_alarm, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(s_row_alarm, LV_OBJ_FLAG_CLICKABLE);
    lbl = ui_ds_status_line(s_row_alarm, 0, 16, 56, "闹钟", UI_DS_ST_INFO);
    if (NULL != lbl) {
        lv_obj_set_style_text_color(lbl, lv_color_hex(UI_COL_TEXT_MID), 0);
    }
    seg_clock_new(s_row_alarm, &s_clk_alarm, 64, 2, 22, 44, 8, 4, UI_COL_WARN);
    s_btn_alarm_en = ui_ds_btn_at(s_row_alarm, 200, 4, 96, "关", UI_DS_BTN_SECONDARY,
                                  alarm_en_cb);

    /* 7 闹钟步进行：时- 时+ 分- 分+ 一行四钮（回调/编码不变） */
    s_btn_h_dec = ui_ds_btn_at(body, 12, SUI_STEP_Y, 69, "时-", UI_DS_BTN_SECONDARY,
                               alarm_h_cb);
    lv_obj_set_user_data(s_btn_h_dec, (void *)(intptr_t)0);
    s_btn_h_inc = ui_ds_btn_at(body, 85, SUI_STEP_Y, 69, "时+", UI_DS_BTN_SECONDARY,
                               alarm_h_cb);
    lv_obj_set_user_data(s_btn_h_inc, (void *)(intptr_t)1);
    s_btn_m_dec = ui_ds_btn_at(body, 166, SUI_STEP_Y, 69, "分-", UI_DS_BTN_SECONDARY,
                               alarm_m_cb);
    lv_obj_set_user_data(s_btn_m_dec, (void *)(intptr_t)0);
    s_btn_m_inc = ui_ds_btn_at(body, 239, SUI_STEP_Y, 69, "分+", UI_DS_BTN_SECONDARY,
                               alarm_m_cb);
    lv_obj_set_user_data(s_btn_m_inc, (void *)(intptr_t)1);

    /* 运行态（默认隐藏）：标签 + 七段容器 + 结束/继续睡（与 3/4/5 互斥显隐） */
    s_lbl_run_tag = ui_ds_status_line(body, 12, SUI_RUN_TAG_Y, 296, "剩余", UI_DS_ST_INFO);
    lv_obj_set_style_text_align(s_lbl_run_tag, LV_TEXT_ALIGN_CENTER, 0);
    s_box_run_clk = lv_obj_create(body);
    lv_obj_remove_style_all(s_box_run_clk);
    lv_obj_set_pos(s_box_run_clk, 0, SUI_RUN_CLK_Y);
    lv_obj_set_size(s_box_run_clk, 320, 48);
    lv_obj_remove_flag(s_box_run_clk, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(s_box_run_clk, LV_OBJ_FLAG_CLICKABLE);
    seg_clock_new(s_box_run_clk, &s_clk_run, 97, 0, 24, 48, 8, 6, UI_COL_ACCENT);
    s_btn_end = ui_ds_btn_at(body, 12, SUI_START_Y, 144, "结束", UI_DS_BTN_DANGER,
                             sleep_end_cb);
    s_btn_cont = ui_ds_btn_at(body, 164, SUI_START_Y, 144, "继续睡", UI_DS_BTN_SECONDARY,
                              sleep_cont_cb);
    lv_obj_add_flag(s_lbl_run_tag, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_box_run_clk, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_btn_end, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_btn_cont, LV_OBJ_FLAG_HIDDEN);

    /* 编辑副本从持久化设置初始化；单选组首帧即正确（不等 250ms 定时器） */
    {
        SLP_STATUS_T st;

        if (sleepbox_status(&st)) {
            s_set_h = st.alarm_h;
            s_set_m = st.alarm_m;
            btn_pick_state(s_btn_rain, SLP_NOISE_RAIN == st.noise_type);
            btn_pick_state(s_btn_fan, SLP_NOISE_FAN == st.noise_type);
            btn_pick_state(s_btn_v0, 0 == st.vol);
            btn_pick_state(s_btn_v1, 1 == st.vol);
            btn_pick_state(s_btn_v2, 2 == st.vol);
            btn_pick_state(s_btn_m30, 30 == s_sel_min);
            btn_pick_state(s_btn_m60, 60 == s_sel_min);
            btn_pick_state(s_btn_m90, 90 == s_sel_min);
        }
    }

    s_timer = lv_timer_create(timer_cb, 250, NULL);

    PR_NOTICE("SLEEP page ready (ui_ds)");
}

void ui_sleep_on_show(void)
{
    s_visible = true;
    /* shell 生命周期：底部状态行复位为"选择声音与时长…" */
    ui_ds_page_on_show(s_pg);
}

void ui_sleep_on_hide(void)
{
    /* shell 生命周期：关弹窗（本页无 modal，no-op 防御）+ 清状态行。
     * 不停白噪音/闹钟：声音属于数据层；亮度交还 ui_power（页面切走即正常
     * 亮屏）。响铃弹层照常由 timer 建/删（对象挂 shell 页根，切走后不可见
     * 不刷，回页 timer 恢复刷新） */
    ui_ds_page_on_hide(s_pg);
    s_visible = false;
}

void ui_sleep_destroy(void)
{
    if (NULL != s_timer) {
        lv_timer_del(s_timer);
        s_timer = NULL;
    }
    if (NULL != s_overlay) { /* 响铃弹层动态建/删：销毁前兜底回收（挂页根） */
        lv_obj_del(s_overlay);
        s_overlay = NULL;
    }
    /* 删页根即整页回收：全部按钮/两组 seg/运行容器全是 shell 根的子孙件 */
    ui_ds_page_delete(s_pg);
    s_pg = NULL;
    s_lbl_noise_st = NULL;
    s_row_noise = NULL;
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
    s_lbl_run_tag = NULL;
    s_box_run_clk = NULL;
    s_btn_cont = NULL;
    s_btn_end = NULL;
    s_row_alarm = NULL;
    s_btn_alarm_en = NULL;
    s_btn_h_dec = NULL;
    s_btn_h_inc = NULL;
    s_btn_m_dec = NULL;
    s_btn_m_inc = NULL;
    memset(&s_clk_run, 0, sizeof(s_clk_run));
    memset(&s_clk_alarm, 0, sizeof(s_clk_alarm));
    s_visible = false;
    s_tick = 0;
    /* 页壳状态行缓存复位（页已删，下次建页强制重写） */
    s_pg_st_txt[0] = '\0';
    s_pg_st_st = UI_DS_ST_DIM;
    s_pg_st_init = false;

    /* 不停白噪音（P1-1，复查 36）：声音属于数据层 sleepbox，页面拆解只回收
     * UI。离开页面（返回启动器/切 tab）后白噪音与睡前倒计时在 sleepbox 工作
     * 线程继续跑，回页由 sleepbox_status() 快照还原按钮态；停止只发生在三个
     * 显式停点：用户点"白噪音 关"/"结束"（sleepbox_noise_stop/sleep_end）、
     * 睡前倒计时自然到点、闹钟到点（__goto_ring 抢占）——它们都经线程侧
     * __noise_halt() → arb_release(ARB_SRC_NOISE) 精确释放本声源。闹钟调度
     * 与响铃本来就在数据层常驻线程，页面销毁不影响。 */

    PR_NOTICE("SLEEP page destroyed");
}

bool ui_sleep_visible(void)
{
    return s_visible;
}
