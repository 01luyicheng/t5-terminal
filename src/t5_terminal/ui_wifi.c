/**
 * @file ui_wifi.c
 * @brief Wi-Fi 覆盖层：扫描 AP、选择、连接、保存、切换
 *
 * 扫描在 net_app 的 worker 线程里执行，这里只读结果，不在 LVGL 线程做 RF 操作。
 */
#include "ui_wifi.h"

#include "ui_font.h"
#include "ui_kbd.h"
#include "ui_theme.h" /* 波 2c：设计令牌（按钮语义色收编） */
#include "net_app.h"
#include "tal_api.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define WF_W     320
#define WF_H     412
#define WF_ROWS  5

static lv_obj_t *s_ov = NULL;
static lv_obj_t *s_state_lbl = NULL;
static lv_obj_t *s_scan_lbl = NULL;
static lv_obj_t *s_msg_lbl = NULL;
static lv_obj_t *s_ssid_ta = NULL;
static lv_obj_t *s_pass_ta = NULL;
static lv_obj_t *s_row[WF_ROWS];
static lv_obj_t *s_row_lbl[WF_ROWS];
static lv_timer_t *s_timer = NULL;
static char s_msg[80] = "";
static uint32_t s_msg_color = 0x94a3b8;
static NET_APP_STATE_E s_prev_state = NET_APP_IDLE;

static void lbl_set(lv_obj_t *obj, const char *text)
{
    const char *cur = NULL;

    if (NULL == obj) {
        return;
    }
    cur = lv_label_get_text(obj);
    if (NULL != cur && 0 == strcmp(cur, text)) {
        return;
    }
    lv_label_set_text(obj, text);
}

static void msg_set(const char *text, uint32_t color)
{
    snprintf(s_msg, sizeof(s_msg), "%s", text);
    s_msg_color = color;
    if (NULL != s_msg_lbl) {
        lv_label_set_text(s_msg_lbl, s_msg);
        lv_obj_set_style_text_color(s_msg_lbl, lv_color_hex(color), 0);
    }
}

static lv_obj_t *btn_make(lv_obj_t *parent, int x, int y, int w, int h, const char *text,
                          uint32_t bg, lv_event_cb_t cb, void *ud)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_t *lbl = NULL;

    lv_obj_set_pos(btn, x, y);
    lv_obj_set_size(btn, w, h);
    lv_obj_set_style_bg_color(btn, lv_color_hex(bg), 0);
    lv_obj_set_style_radius(btn, 6, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_pad_all(btn, 0, 0);

    lbl = lv_label_create(btn);
    lv_label_set_text(lbl, text);
    lv_obj_set_style_text_font(lbl, &lv_font_cjk_16, 0);
    lv_obj_set_style_text_color(lbl, lv_color_hex(0xffffff), 0);
    lv_obj_center(lbl);

    if (cb) {
        lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, ud);
    }

    return btn;
}

static lv_obj_t *ta_make(lv_obj_t *parent, int y, const char *text, const char *hint)
{
    lv_obj_t *ta = lv_textarea_create(parent);

    lv_obj_set_pos(ta, 12, y);
    lv_obj_set_size(ta, WF_W - 24, 32);
    lv_textarea_set_one_line(ta, true);
    lv_textarea_set_text(ta, text);
    lv_textarea_set_placeholder_text(ta, hint);
    lv_obj_set_style_text_font(ta, &lv_font_cjk_16, 0);
    lv_obj_set_style_pad_all(ta, 2, 0);

    return ta;
}

static void ta_focus_cb(lv_event_t *e)
{
    ui_kbd_bind((lv_obj_t *)lv_event_get_target(e));
}

static void row_cb(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    NET_APP_AP_T ap;

    if (!net_app_scan_get(idx, &ap)) {
        return;
    }
    if (NULL != s_ssid_ta) {
        lv_textarea_set_text(s_ssid_ta, ap.ssid);
        ui_kbd_bind(s_ssid_ta);
        ui_kbd_show();
    }
    msg_set("已填入 SSID，输入密码后点「连接」", 0xfbbf24);
}

static void scan_cb(lv_event_t *e)
{
    (void)e;

    if (OPRT_OK != net_app_scan_start()) {
        msg_set("扫描启动失败（可能正在进行）", 0xf87171);
        return;
    }
    msg_set("扫描中…", 0xfbbf24);
}

static void save_cb(lv_event_t *e)
{
    const char *ssid = NULL;
    const char *pass = NULL;

    (void)e;

    ssid = (NULL != s_ssid_ta) ? lv_textarea_get_text(s_ssid_ta) : "";
    pass = (NULL != s_pass_ta) ? lv_textarea_get_text(s_pass_ta) : "";
    if ('\0' == ssid[0]) {
        msg_set("SSID 不能为空", 0xf87171);
        return;
    }

    if (OPRT_OK != net_app_save_cfg(ssid, pass)) {
        msg_set("保存失败", 0xf87171);
        return;
    }
    msg_set("已保存，下次开机会自动连接", 0x4ade80);
}

static void conn_cb(lv_event_t *e)
{
    const char *ssid = NULL;
    const char *pass = NULL;

    (void)e;

    ssid = (NULL != s_ssid_ta) ? lv_textarea_get_text(s_ssid_ta) : "";
    pass = (NULL != s_pass_ta) ? lv_textarea_get_text(s_pass_ta) : "";
    if ('\0' == ssid[0]) {
        msg_set("SSID 不能为空", 0xf87171);
        return;
    }

    /* 连接 = 保存 + 切换：先落盘，再发起连接，失败也会被断线自愈接管 */
    (void)net_app_save_cfg(ssid, pass);
    if (OPRT_OK != net_app_wifi_connect(ssid, pass)) {
        msg_set("连接请求失败", 0xf87171);
        return;
    }
    ui_kbd_hide();
    msg_set("正在切换网络…", 0xfbbf24);
}

static void tick_cb(lv_timer_t *t)
{
    char buf[96];
    int st = 0;
    int n = 0;
    int i = 0;

    (void)t;
    if (NULL == s_ov) {
        return;
    }

    /* 状态翻转时给一句明确反馈，避免"正在切换网络…"一直挂着 */
    {
        NET_APP_STATE_E now_st = net_app_state();

        if (now_st != s_prev_state) {
            if (NET_APP_ONLINE == now_st) {
                msg_set("连接成功", 0x4ade80);
            } else if (NET_APP_FAIL == now_st && NET_APP_CONNECTING == s_prev_state) {
                msg_set("连接失败，正在退避重试", 0xf87171);
            }
            s_prev_state = now_st;
        }
    }

    st = net_app_scan_state();
    n = net_app_scan_count();

    switch (st) {
    case 1:
        snprintf(buf, sizeof(buf), "扫描中…");
        break;
    case 2:
        snprintf(buf, sizeof(buf), "找到 %d 个网络", n);
        break;
    case 3:
        snprintf(buf, sizeof(buf), "扫描失败");
        break;
    default:
        snprintf(buf, sizeof(buf), "点「扫描」开始");
        break;
    }
    lbl_set(s_scan_lbl, buf);

    /* 状态行：联网状态 + SSID + IP */
    if (NET_APP_ONLINE == net_app_state()) {
        snprintf(buf, sizeof(buf), "已连接 %s  IP %s", net_app_ssid(), net_app_ip());
        lv_obj_set_style_text_color(s_state_lbl, lv_color_hex(0x4ade80), 0);
    } else if (NET_APP_CONNECTING == net_app_state()) {
        snprintf(buf, sizeof(buf), "连接中… %s", net_app_ssid());
        lv_obj_set_style_text_color(s_state_lbl, lv_color_hex(0xfbbf24), 0);
    } else if (NET_APP_FAIL == net_app_state()) {
        snprintf(buf, sizeof(buf), "失败 %u 次，重试中（若一直失败请查密码/加密方式）",
                 (unsigned)net_app_reconnect_count());
        lv_obj_set_style_text_color(s_state_lbl, lv_color_hex(0xf87171), 0);
    } else {
        snprintf(buf, sizeof(buf), "未联网（%s）", net_app_state_text());
        lv_obj_set_style_text_color(s_state_lbl, lv_color_hex(0x94a3b8), 0);
    }
    lbl_set(s_state_lbl, buf);

    for (i = 0; i < WF_ROWS; i++) {
        NET_APP_AP_T ap;

        if (i >= n || !net_app_scan_get(i, &ap)) {
            lv_obj_add_flag(s_row[i], LV_OBJ_FLAG_HIDDEN);
            continue;
        }
        lv_obj_remove_flag(s_row[i], LV_OBJ_FLAG_HIDDEN);
        snprintf(buf, sizeof(buf), "%.20s  %d dB  ch%u%s", ap.ssid, (int)ap.rssi,
                 (unsigned)ap.channel, (ap.security > 0) ? "  []" : "");
        lbl_set(s_row_lbl[i], buf);
        /* 已连上的 AP 用绿色标出，方便确认当前在哪个网络 */
        lv_obj_set_style_text_color(
            s_row_lbl[i],
            lv_color_hex((NET_APP_ONLINE == net_app_state() &&
                          0 == strcmp(ap.ssid, net_app_ssid()))
                             ? 0x4ade80
                             : 0xcbd5e1),
            0);
    }
}

static void close_cb(lv_event_t *e)
{
    (void)e;

    if (NULL != s_timer) {
        lv_timer_delete(s_timer);
        s_timer = NULL;
    }
    if (NULL != s_ov) {
        lv_obj_delete(s_ov);
        s_ov = NULL;
    }
}

void ui_wifi_open(void)
{
    char ssid[33] = "";
    char pass[65] = "";
    lv_obj_t *lbl = NULL;
    int i = 0;

    if (NULL != s_ov) {
        lv_obj_move_foreground(s_ov);
        tick_cb(NULL);
        return;
    }

    (void)net_app_load_cfg(ssid, sizeof(ssid), pass, sizeof(pass));

    s_prev_state = net_app_state();
    s_msg[0] = '\0';
    s_msg_color = 0x94a3b8;

    s_ov = lv_obj_create(lv_screen_active());
    lv_obj_remove_style_all(s_ov);
    lv_obj_set_size(s_ov, WF_W, WF_H);
    lv_obj_set_pos(s_ov, 0, 0);
    lv_obj_set_style_bg_color(s_ov, lv_color_hex(0x0b1220), 0);
    lv_obj_set_style_bg_opa(s_ov, LV_OPA_COVER, 0);
    lv_obj_add_flag(s_ov, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(s_ov, LV_OBJ_FLAG_SCROLLABLE);

    lbl = lv_label_create(s_ov);
    lv_label_set_text(lbl, "Wi-Fi");
    lv_obj_set_style_text_font(lbl, &lv_font_cjk_16, 0);
    lv_obj_set_style_text_color(lbl, lv_color_hex(UI_COL_TEXT_HI), 0);
    lv_obj_set_pos(lbl, 12, 10);

    btn_make(s_ov, 244, 6, 64, 28, "关闭", 0x334155, close_cb, NULL);

    s_state_lbl = lv_label_create(s_ov);
    lv_label_set_text(s_state_lbl, "未联网");
    lv_obj_set_style_text_font(s_state_lbl, &lv_font_cjk_16, 0);
    lv_obj_set_style_text_color(s_state_lbl, lv_color_hex(0x94a3b8), 0);
    lv_obj_set_pos(s_state_lbl, 12, 40);
    lv_obj_set_width(s_state_lbl, WF_W - 24);
    lv_label_set_long_mode(s_state_lbl, LV_LABEL_LONG_DOT);

    btn_make(s_ov, 12, 64, 96, 32, "扫描", 0x2563eb, scan_cb, NULL);
    btn_make(s_ov, 112, 64, 96, 32, "连接", UI_COL_TEAL, conn_cb, NULL);
    btn_make(s_ov, 212, 64, 96, 32, "保存", 0x334155, save_cb, NULL);

    lbl = lv_label_create(s_ov);
    lv_label_set_text(lbl, "SSID");
    lv_obj_set_style_text_font(lbl, &lv_font_cjk_16, 0);
    lv_obj_set_style_text_color(lbl, lv_color_hex(0x94a3b8), 0);
    lv_obj_set_pos(lbl, 12, 104);

    s_ssid_ta = ta_make(s_ov, 122, ssid, "点已扫描到网络或直接输入");
    lv_obj_add_event_cb(s_ssid_ta, ta_focus_cb, LV_EVENT_FOCUSED, NULL);

    lbl = lv_label_create(s_ov);
    lv_label_set_text(lbl, "密码（开放网络留空）");
    lv_obj_set_style_text_font(lbl, &lv_font_cjk_16, 0);
    lv_obj_set_style_text_color(lbl, lv_color_hex(0x94a3b8), 0);
    lv_obj_set_pos(lbl, 12, 160);

    s_pass_ta = ta_make(s_ov, 178, pass, "Wi-Fi 密码");
    lv_textarea_set_password_mode(s_pass_ta, true);
    lv_obj_add_event_cb(s_pass_ta, ta_focus_cb, LV_EVENT_FOCUSED, NULL);

    s_scan_lbl = lv_label_create(s_ov);
    lv_label_set_text(s_scan_lbl, "点「扫描」开始");
    lv_obj_set_style_text_font(s_scan_lbl, &lv_font_cjk_16, 0);
    lv_obj_set_style_text_color(s_scan_lbl, lv_color_hex(0x7dd3fc), 0);
    lv_obj_set_pos(s_scan_lbl, 12, 216);

    for (i = 0; i < WF_ROWS; i++) {
        s_row[i] = btn_make(s_ov, 12, 240 + i * 30, WF_W - 24, 28, "", 0x1e293b, row_cb,
                            (void *)(intptr_t)i);
        s_row_lbl[i] = lv_obj_get_child(s_row[i], 0);
        lv_obj_set_style_text_font(s_row_lbl[i], &lv_font_cjk_16, 0);
        lv_obj_set_style_text_color(s_row_lbl[i], lv_color_hex(0xcbd5e1), 0);
        lv_obj_add_flag(s_row[i], LV_OBJ_FLAG_HIDDEN);
    }

    s_msg_lbl = lv_label_create(s_ov);
    lv_label_set_text(s_msg_lbl, "");
    lv_obj_set_style_text_font(s_msg_lbl, &lv_font_cjk_16, 0);
    lv_obj_set_style_text_color(s_msg_lbl, lv_color_hex(s_msg_color), 0);
    lv_obj_set_pos(s_msg_lbl, 12, 392);
    lv_obj_set_width(s_msg_lbl, WF_W - 24);
    lv_label_set_long_mode(s_msg_lbl, LV_LABEL_LONG_DOT);

    s_timer = lv_timer_create(tick_cb, 500, NULL);
    tick_cb(NULL);
}
