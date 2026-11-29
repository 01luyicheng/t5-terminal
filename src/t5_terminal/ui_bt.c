/**
 * @file ui_bt.c
 * @brief 蓝牙覆盖层：开关、扫描列表（最多 8 行可视）、连接/断开
 *
 * 行控件固定创建、只改文字与显隐，避免每次扫描重建对象产生堆碎片。
 */

#include "ui_bt.h"
#include "ui_font.h"
#include "bt_app.h"
#include "ui_theme.h" /* 波 2c：设计令牌（按钮语义色收编） */
#include "tal_api.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define BT_W    320
#define BT_H    412
#define BT_ROWS 8

static lv_obj_t *s_ov = NULL;
static lv_obj_t *s_state_lbl = NULL;
static lv_obj_t *s_power_btn = NULL;
static lv_obj_t *s_power_lbl = NULL;
static lv_obj_t *s_scan_btn = NULL;
static lv_obj_t *s_scan_lbl = NULL;
static lv_obj_t *s_disc_btn = NULL;
static lv_obj_t *s_msg_lbl = NULL;
static lv_obj_t *s_row[BT_ROWS];
static lv_obj_t *s_row_lbl[BT_ROWS];
static lv_timer_t *s_timer = NULL;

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
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);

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

static void row_cb(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);

    (void)e;
    (void)bt_app_connect(idx);
}

static void power_cb(lv_event_t *e)
{
    (void)e;
    (void)bt_app_enable(!bt_app_enabled());
}

static void scan_cb(lv_event_t *e)
{
    bool stop = (BT_APP_SCANNING == bt_app_state());

    (void)e;
    (void)bt_app_scan(!stop);
}

static void disc_cb(lv_event_t *e)
{
    (void)e;
    (void)bt_app_disconnect();
}

static void tick_cb(lv_timer_t *t)
{
    char buf[80];
    int n = 0;
    int i = 0;
    BT_APP_STATE_E st = BT_APP_OFF;

    (void)t;
    if (NULL == s_ov) {
        return;
    }

    st = bt_app_state();
    n = bt_app_dev_count();

    switch (st) {
    case BT_APP_OFF:
        snprintf(buf, sizeof(buf), "状态：已关闭");
        break;
    case BT_APP_IDLE:
        snprintf(buf, sizeof(buf), "状态：已开启，未连接");
        break;
    case BT_APP_SCANNING:
        snprintf(buf, sizeof(buf), "状态：扫描中（%d 台）", n);
        break;
    case BT_APP_LINKING:
        snprintf(buf, sizeof(buf), "状态：连接中…");
        break;
    case BT_APP_CONNECTED:
        snprintf(buf, sizeof(buf), "状态：已连接 %s", bt_app_peer_name());
        break;
    default:
        snprintf(buf, sizeof(buf), "状态：未知");
        break;
    }
    lbl_set(s_state_lbl, buf);
    lv_obj_set_style_text_color(s_state_lbl,
                                 lv_color_hex((BT_APP_CONNECTED == st) ? 0x4ade80 : 0x94a3b8), 0);

    lbl_set(s_power_lbl, bt_app_enabled() ? "关闭蓝牙" : "开启蓝牙");
    lv_obj_set_style_bg_color(s_power_btn, lv_color_hex(bt_app_enabled() ? 0xdc2626 : 0x2563eb), 0);

    lbl_set(s_scan_lbl, (BT_APP_SCANNING == st) ? "停止扫描" : "扫描");
    lv_obj_set_style_bg_color(s_scan_btn,
                              lv_color_hex((BT_APP_SCANNING == st) ? UI_COL_AMBER : UI_COL_TEAL), 0);
    lv_obj_set_style_opa(s_scan_btn, bt_app_enabled() ? LV_OPA_COVER : LV_OPA_40, 0);

    lv_obj_set_style_opa(s_disc_btn, (BT_APP_CONNECTED == st) ? LV_OPA_COVER : LV_OPA_40, 0);

    for (i = 0; i < BT_ROWS; i++) {
        BT_APP_DEV_T dev;

        if (i >= n || !bt_app_dev_get(i, &dev)) {
            lv_obj_add_flag(s_row[i], LV_OBJ_FLAG_HIDDEN);
            continue;
        }

        lv_obj_remove_flag(s_row[i], LV_OBJ_FLAG_HIDDEN);
        snprintf(buf, sizeof(buf), "%.16s  %02X:%02X:%02X..  %d dB",
                 ('\0' != dev.name[0]) ? dev.name : "(未命名)", dev.addr[5], dev.addr[4],
                 dev.addr[3], (int)dev.rssi);
        lbl_set(s_row_lbl[i], buf);
        lv_obj_set_style_bg_color(s_row[i], lv_color_hex(0x1e293b), 0);
    }

    lbl_set(s_msg_lbl, bt_app_msg());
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

void ui_bt_open(void)
{
    lv_obj_t *lbl = NULL;
    int i = 0;

    if (NULL != s_ov) {
        lv_obj_move_foreground(s_ov);
        tick_cb(NULL);
        return;
    }

    s_ov = lv_obj_create(lv_screen_active());
    lv_obj_remove_style_all(s_ov);
    lv_obj_set_size(s_ov, BT_W, BT_H);
    lv_obj_set_pos(s_ov, 0, 0);
    lv_obj_set_style_bg_color(s_ov, lv_color_hex(0x0b1220), 0);
    lv_obj_set_style_bg_opa(s_ov, LV_OPA_COVER, 0);
    lv_obj_add_flag(s_ov, LV_OBJ_FLAG_CLICKABLE);

    lbl = lv_label_create(s_ov);
    lv_label_set_text(lbl, "蓝牙（BLE）");
    lv_obj_set_style_text_font(lbl, &lv_font_cjk_16, 0);
    lv_obj_set_style_text_color(lbl, lv_color_hex(UI_COL_TEXT_HI), 0);
    lv_obj_set_pos(lbl, 12, 10);

    /* 关闭按钮（右侧） */
    {
        lv_obj_t *btn = btn_make(s_ov, 244, 6, 64, 28, "关闭", 0x334155, close_cb, NULL);

        (void)btn;
    }

    s_state_lbl = lv_label_create(s_ov);
    lv_label_set_text(s_state_lbl, "状态：已关闭");
    lv_obj_set_style_text_font(s_state_lbl, &lv_font_cjk_16, 0);
    lv_obj_set_style_text_color(s_state_lbl, lv_color_hex(0x94a3b8), 0);
    lv_obj_set_pos(s_state_lbl, 12, 40);
    lv_obj_set_width(s_state_lbl, BT_W - 24);

    s_power_btn = btn_make(s_ov, 12, 66, 96, 32, "开启蓝牙", 0x2563eb, power_cb, NULL);
    s_power_lbl = lv_obj_get_child(s_power_btn, 0);
    s_scan_btn = btn_make(s_ov, 112, 66, 96, 32, "扫描", UI_COL_TEAL, scan_cb, NULL);
    s_scan_lbl = lv_obj_get_child(s_scan_btn, 0);
    s_disc_btn = btn_make(s_ov, 212, 66, 96, 32, "断开", 0x334155, disc_cb, NULL);

    for (i = 0; i < BT_ROWS; i++) {
        s_row[i] = btn_make(s_ov, 12, 108 + i * 30, BT_W - 24, 28, "", 0x1e293b, row_cb,
                            (void *)(intptr_t)i);
        s_row_lbl[i] = lv_obj_get_child(s_row[i], 0);
        lv_obj_set_style_text_font(s_row_lbl[i], &lv_font_cjk_16, 0);
        lv_obj_set_style_text_color(s_row_lbl[i], lv_color_hex(0xcbd5e1), 0);
        lv_obj_add_flag(s_row[i], LV_OBJ_FLAG_HIDDEN);
    }

    s_msg_lbl = lv_label_create(s_ov);
    lv_label_set_text(s_msg_lbl, "");
    lv_obj_set_style_text_font(s_msg_lbl, &lv_font_cjk_16, 0);
    lv_obj_set_style_text_color(s_msg_lbl, lv_color_hex(0xfbbf24), 0);
    lv_obj_set_pos(s_msg_lbl, 12, 356);
    lv_obj_set_width(s_msg_lbl, BT_W - 24);
    lv_label_set_long_mode(s_msg_lbl, LV_LABEL_LONG_DOT);

    lbl = lv_label_create(s_ov);
    lv_label_set_text(lbl, "点设备发起连接；配对确认由对端弹出");
    lv_obj_set_style_text_font(lbl, &lv_font_cjk_16, 0);
    lv_obj_set_style_text_color(lbl, lv_color_hex(0x64748b), 0);
    lv_obj_set_pos(lbl, 12, 380);

    s_timer = lv_timer_create(tick_cb, 400, NULL);
    tick_cb(NULL);
}
