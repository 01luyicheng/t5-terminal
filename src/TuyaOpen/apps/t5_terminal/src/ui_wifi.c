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
#include "ui_ds.h"    /* 阶段3-B：标签/文本框/按钮统一走 ui_ds 工厂 */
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
static uint32_t s_msg_color = UI_COL_TEXT_MID;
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

/* 阶段3-B：通用标签走 ui_ds 组件（cjk_16/字表核对内建，消除 C4 直引字体） */
static lv_obj_t *mk_label(lv_obj_t *parent, const char *text, uint32_t color)
{
    lv_obj_t *lbl = ui_ds_status_line(parent, 0, 0, 0, text, UI_DS_ST_INFO);

    if (NULL != lbl) {
        lv_obj_set_style_text_color(lbl, lv_color_hex(color), 0);
    }
    return lbl;
}

/* 阶段3-B：按钮走 ui_ds 工厂（按下态/白字/字表核对内建，补上原缺失的
 * 按下反馈）。保持原 lv_event_cb_t 回调与 ud：cb=NULL 建钮后挂原回调。 */
static lv_obj_t *btn_make(lv_obj_t *parent, int x, int y, int w, int h, const char *text,
                          ui_ds_btn_style_t style, lv_event_cb_t cb, void *ud)
{
    lv_obj_t *btn = ui_ds_btn_bar_at(parent, x, y, w, h, text, style, NULL);

    if (cb) {
        lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, ud);
    }
    return btn;
}

static lv_obj_t *ta_make(lv_obj_t *parent, int y, const char *text, const char *hint)
{
    /* 阶段3-B：ui_ds_textfield（描边/聚焦/字体内建）。pg=NULL：float 覆盖层
     * 关闭整层删除，收键盘由 conn_cb/close_cb 显式处理 */
    lv_obj_t *ta = ui_ds_textfield(NULL, parent, 12, y, WF_W - 24, 32, hint, 0, false);

    lv_textarea_set_text(ta, text);
    lv_obj_set_style_pad_all(ta, 2, 0); /* 保持迁移前文本内边距 */
    return ta;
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
    msg_set("已填入 SSID，输入密码后点「连接」", UI_COL_WARN);
}

static void scan_cb(lv_event_t *e)
{
    (void)e;

    if (OPRT_OK != net_app_scan_start()) {
        msg_set("扫描启动失败（可能正在进行）", UI_COL_ERR_TEXT);
        return;
    }
    msg_set("扫描中…", UI_COL_WARN);
}

static void save_cb(lv_event_t *e)
{
    const char *ssid = NULL;
    const char *pass = NULL;

    (void)e;

    ssid = (NULL != s_ssid_ta) ? lv_textarea_get_text(s_ssid_ta) : "";
    pass = (NULL != s_pass_ta) ? lv_textarea_get_text(s_pass_ta) : "";
    if ('\0' == ssid[0]) {
        msg_set("SSID 不能为空", UI_COL_ERR_TEXT);
        return;
    }

    if (OPRT_OK != net_app_save_cfg(ssid, pass)) {
        msg_set("保存失败", UI_COL_ERR_TEXT);
        return;
    }
    msg_set("已保存，下次开机会自动连接", UI_COL_OK);
}

static void conn_cb(lv_event_t *e)
{
    const char *ssid = NULL;
    const char *pass = NULL;

    (void)e;

    ssid = (NULL != s_ssid_ta) ? lv_textarea_get_text(s_ssid_ta) : "";
    pass = (NULL != s_pass_ta) ? lv_textarea_get_text(s_pass_ta) : "";
    if ('\0' == ssid[0]) {
        msg_set("SSID 不能为空", UI_COL_ERR_TEXT);
        return;
    }

    /* 连接 = 保存 + 切换：先落盘，再发起连接，失败也会被断线自愈接管 */
    (void)net_app_save_cfg(ssid, pass);
    if (OPRT_OK != net_app_wifi_connect(ssid, pass)) {
        msg_set("连接请求失败", UI_COL_ERR_TEXT);
        return;
    }
    ui_kbd_hide();
    msg_set("正在切换网络…", UI_COL_WARN);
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
                msg_set("连接成功", UI_COL_OK);
            } else if (NET_APP_FAIL == now_st && NET_APP_CONNECTING == s_prev_state) {
                msg_set("连接失败，正在退避重试", UI_COL_ERR_TEXT);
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
        lv_obj_set_style_text_color(s_state_lbl, lv_color_hex(UI_COL_OK), 0);
    } else if (NET_APP_CONNECTING == net_app_state()) {
        snprintf(buf, sizeof(buf), "连接中… %s", net_app_ssid());
        lv_obj_set_style_text_color(s_state_lbl, lv_color_hex(UI_COL_WARN), 0);
    } else if (NET_APP_FAIL == net_app_state()) {
        snprintf(buf, sizeof(buf), "失败 %u 次，重试中（若一直失败请查密码/加密方式）",
                 (unsigned)net_app_reconnect_count());
        lv_obj_set_style_text_color(s_state_lbl, lv_color_hex(UI_COL_ERR_TEXT), 0);
    } else {
        snprintf(buf, sizeof(buf), "未联网（%s）", net_app_state_text());
        lv_obj_set_style_text_color(s_state_lbl, lv_color_hex(UI_COL_TEXT_MID), 0);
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
                             ? UI_COL_OK
                             : UI_COL_TEXT_HI),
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
    s_msg_color = UI_COL_TEXT_MID;

    s_ov = lv_obj_create(lv_screen_active());
    lv_obj_remove_style_all(s_ov);
    lv_obj_set_size(s_ov, WF_W, WF_H);
    lv_obj_set_pos(s_ov, 0, 0);
    lv_obj_set_style_bg_color(s_ov, lv_color_hex(UI_COL_BG), 0);
    lv_obj_set_style_bg_opa(s_ov, LV_OPA_COVER, 0);
    lv_obj_add_flag(s_ov, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(s_ov, LV_OBJ_FLAG_SCROLLABLE);

    lbl = mk_label(s_ov, "Wi-Fi", UI_COL_TEXT_HI);
    lv_obj_set_pos(lbl, 12, 10);

    btn_make(s_ov, 244, 6, 64, 28, "关闭", UI_DS_BTN_SECONDARY, close_cb, NULL);

    s_state_lbl = mk_label(s_ov, "未联网", UI_COL_TEXT_MID);
    lv_obj_set_pos(s_state_lbl, 12, 40);
    lv_obj_set_width(s_state_lbl, WF_W - 24);
    lv_label_set_long_mode(s_state_lbl, LV_LABEL_LONG_DOT);

    btn_make(s_ov, 12, 64, 96, 32, "扫描", UI_DS_BTN_PRIMARY, scan_cb, NULL);
    btn_make(s_ov, 112, 64, 96, 32, "连接", UI_DS_BTN_TEAL, conn_cb, NULL);
    btn_make(s_ov, 212, 64, 96, 32, "保存", UI_DS_BTN_SECONDARY, save_cb, NULL);

    lbl = mk_label(s_ov, "SSID", UI_COL_TEXT_MID);
    lv_obj_set_pos(lbl, 12, 104);

    s_ssid_ta = ta_make(s_ov, 122, ssid, "点已扫描到网络或直接输入");

    lbl = mk_label(s_ov, "密码（开放网络留空）", UI_COL_TEXT_MID);
    lv_obj_set_pos(lbl, 12, 160);

    s_pass_ta = ta_make(s_ov, 178, pass, "Wi-Fi 密码");
    lv_textarea_set_password_mode(s_pass_ta, true);

    s_scan_lbl = mk_label(s_ov, "点「扫描」开始", UI_COL_ACCENT);
    lv_obj_set_pos(s_scan_lbl, 12, 216);

    for (i = 0; i < WF_ROWS; i++) {
        s_row[i] = btn_make(s_ov, 12, 240 + i * 30, WF_W - 24, 28, "", UI_DS_BTN_CARD, row_cb,
                            (void *)(intptr_t)i);
        s_row_lbl[i] = lv_obj_get_child(s_row[i], 0);
        lv_obj_set_style_text_color(s_row_lbl[i], lv_color_hex(UI_COL_TEXT_HI), 0);
        lv_obj_add_flag(s_row[i], LV_OBJ_FLAG_HIDDEN);
    }

    s_msg_lbl = mk_label(s_ov, "", s_msg_color);
    lv_obj_set_pos(s_msg_lbl, 12, 392);
    lv_obj_set_width(s_msg_lbl, WF_W - 24);
    lv_label_set_long_mode(s_msg_lbl, LV_LABEL_LONG_DOT);

    s_timer = lv_timer_create(tick_cb, 500, NULL);
    tick_cb(NULL);
}
