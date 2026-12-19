/**
 * @file ui_bt.c
 * @brief 蓝牙子页（设置页第 9 子页）：开关、扫描列表（最多 12 项）、连接/断开
 *
 * r4a3：原 320x412 独立覆盖层（ui_bt_open）废除，形态收敛为
 * ui_ds_page_shell 页壳 + ui_ds_list 设备列表，与另外 8 个设置子页一致。
 * 入口收敛：开/关蓝牙 = body 开关行右侧按钮；扫描/停止 = 页头主操作
 * （再点一次停止）；连接 = 点设备行；断开 = 点已连接行（或关蓝牙，
 * bt_app_enable(false) 内部先停扫描并断开）；底层错误与状态 = 页壳状态行。
 * 400ms 定时器仅在 on_show 后运行；蓝牙状态/设备数量/连接对端任一变化才
 * 重建列表，状态行/空态/开关钮文本没变不重复 set（同 ui_wifi 口径）。
 */

#include "ui_bt.h"

#include "bt_app.h"
#include "ui_theme.h"
#include "tal_api.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* 行文本静态存储：ui_ds_list_item_t 的 text/right 是引用、组件不拷贝。
 * 名字最长 BT_APP_NAME_LEN(20)+1；"(未命名)" 占位走常量串不进该数组 */
static char s_dev_txt[BT_APP_MAX_DEV][BT_APP_NAME_LEN + 2];
static char s_right_txt[BT_APP_MAX_DEV][16];
static ui_ds_list_item_t s_items[BT_APP_MAX_DEV];

static ui_ds_page_t *s_pg = NULL;  /* 页壳（根容器初始隐藏） */
static ui_ds_list_t *s_ls = NULL;  /* 设备列表 */
static lv_obj_t *s_sw_btn = NULL;  /* 开关行右侧按钮 */
static ui_bt_cb_t s_back_cb = NULL;
static lv_timer_t *s_timer = NULL;

static int s_last_st = -1;   /* 上次刷新时的蓝牙状态（变化才重建列表） */
static int s_last_n = -1;    /* 上次刷新时的设备数量（变化才重建列表） */
static int s_prev_st = -1;   /* 上一轮状态（判"扫描结束仍无结果"空态） */
static char s_status_buf[96]; /* 上次状态行文本（没变不重复 set） */
static char s_empty_buf[48];  /* 上次空态文案（没变不重复 set） */
static bool s_sw_last = false;  /* 上次开关态（变化才改按钮文案/色） */
static bool s_sw_init = false;

/* r4d P1：最近一次操作（开关/扫描/连接/断开）的同步失败原因。
 * 底层 bt_app_msg() 多数时候是状态回声（"蓝牙已开启""扫描中…"等），不能
 * 一律当错误染红；只有操作本身返回非 0 才收消息进 s_err */
static char s_err[96] = "";

/* 操作结果记账：rt != 0 = 同步失败，收 bt_app_msg() 当错误文案；rt == 0 清空。
 * 异步报错（连接失败/扫描启动失败等沿）不在本函数职责内，
 * 由 bt_refresh 状态行优先级 2 承接 */
static void op_result(int rt)
{
    const char *msg = bt_app_msg();

    if (0 != rt && NULL != msg && '\0' != msg[0]) {
        snprintf(s_err, sizeof(s_err), "%s", msg);
    } else {
        s_err[0] = '\0';
    }
}

/* 页头"扫描"：蓝牙未开启什么都不做（状态行由定时器维持"蓝牙未开启"）；
 * 正在扫描 → 停止；否则 → 开始 */
static void scan_toggle_cb(void)
{
    if (!bt_app_enabled()) {
        return;
    }
    op_result(bt_app_scan(BT_APP_SCANNING != bt_app_state()));
}

/* 开关行右侧按钮：开↔关（关闭时底层先停扫描并断开） */
static void power_toggle_cb(void *ud)
{
    (void)ud;
    op_result(bt_app_enable(!bt_app_enabled()));
}

/* 点设备行：点的是当前已连接的对端 → 断开；否则 → 连接。
 * 已连接判定 = BT_APP_CONNECTED 且设备名与 bt_app_peer_name() 相同（按名
 * 非按位，重建安全）；从 item->ud 取回设备下标发起连接；dev_get 重拿原始
 * 名字比较，避免"(未命名)"占位与空对端名误配 */
static void list_click_cb(const ui_ds_list_item_t *it)
{
    int idx = 0;
    BT_APP_DEV_T dev;

    if (NULL == it) {
        return;
    }
    idx = (int)(intptr_t)it->ud;
    if (BT_APP_CONNECTED == bt_app_state() && '\0' != bt_app_peer_name()[0] &&
        bt_app_dev_get(idx, &dev) && 0 == strcmp(dev.name, bt_app_peer_name())) {
        op_result(bt_app_disconnect());
    } else {
        op_result(bt_app_connect(idx));
    }
}

/* 按快照刷新：开关钮 / 状态行 / 列表 / 空态（各自文本没变不重复 set） */
static void bt_refresh(void)
{
    int st = (int)bt_app_state();
    int n = bt_app_dev_count();
    int i = 0;
    int m = 0;
    bool on = bt_app_enabled();
    bool conn = (BT_APP_CONNECTED == st);
    const char *peer = bt_app_peer_name();
    const char *msg = bt_app_msg();
    char buf[96];
    const char *empty = NULL;

    if (NULL == s_pg || NULL == s_ls) {
        return;
    }

    /* ---- 开关行按钮：开=SUCCESS"开" / 关=SECONDARY"关" ---- */
    if (!s_sw_init || on != s_sw_last) {
        s_sw_last = on;
        s_sw_init = true;
        ui_ds_btn_set_text(s_sw_btn, on ? "开" : "关");
        ui_ds_btn_set_style(s_sw_btn, on ? UI_DS_BTN_SUCCESS : UI_DS_BTN_SECONDARY);
    }

    /* ---- 页壳状态行（r4d P1 优先级）：1 同步操作失败 s_err（ERR）；
     * 2 异步报错（底层消息以"连接失败/蓝牙初始化失败/扫描启动失败"开头，
     * ERR）；3 断开后的"已断开（原因…）"回声（WARN）；4 状态回声（按状态
     * 给语义色）。注意"蓝牙未开启""扫描中…"等回声不再一律染红 ---- */
    {
        ui_ds_st_t stx = UI_DS_ST_INFO;

        if ('\0' != s_err[0]) {
            snprintf(buf, sizeof(buf), "%s", s_err);
            stx = UI_DS_ST_ERR;
        } else if (NULL != msg && (0 == strncmp(msg, "连接失败", 12) ||
                 0 == strncmp(msg, "蓝牙初始化失败", 21) ||
                 0 == strncmp(msg, "扫描启动失败", 18))) {
            snprintf(buf, sizeof(buf), "%s", msg);
            stx = UI_DS_ST_ERR;
        } else if (BT_APP_IDLE == st && NULL != msg && 0 == strncmp(msg, "已断开", 9)) {
            snprintf(buf, sizeof(buf), "%s", msg); /* 如"已断开（原因 0x..）" */
            stx = UI_DS_ST_WARN;
        } else {
            switch (st) {
            case BT_APP_IDLE:
                snprintf(buf, sizeof(buf), "已开启，未连接");
                stx = UI_DS_ST_INFO;
                break;
            case BT_APP_SCANNING:
                snprintf(buf, sizeof(buf), "扫描中…（%d 台），再点「扫描」停止", n);
                stx = UI_DS_ST_WARN;
                break;
            case BT_APP_LINKING:
                snprintf(buf, sizeof(buf), "正在连接 …");
                stx = UI_DS_ST_WARN;
                break;
            case BT_APP_CONNECTED:
                snprintf(buf, sizeof(buf), "已连接 %s", (NULL != peer) ? peer : "");
                stx = UI_DS_ST_OK;
                break;
            case BT_APP_OFF:
            default:
                snprintf(buf, sizeof(buf), "点「开」打开蓝牙"); /* r9：状态行指路，列表空态仍为"蓝牙未开启" */
                stx = UI_DS_ST_INFO;
                break;
            }
        }
        if (0 != strcmp(buf, s_status_buf)) {
            snprintf(s_status_buf, sizeof(s_status_buf), "%s", buf);
            ui_ds_page_status(s_pg, s_status_buf, stx);
        }
    }

    /* ---- 设备列表（状态/数量任一变化才重建；rssi 过期按规格不追刷）----
     * r4d P2：蓝牙未开启时显示用的设备数量当 0——关闭后之前扫到的设备行
     * 不再残留（列表清空 + 空态"蓝牙未开启"）。放在提前返回判断之前，
     * 保证 OFF 态下 n 压 0 也能触发一次重建 */
    if (!on) {
        n = 0;
    }
    if (st == s_last_st && n == s_last_n) {
        s_prev_st = st;
        return;
    }
    s_last_st = st;
    s_last_n = n;

    m = 0;
    for (i = 0; i < n && i < BT_APP_MAX_DEV; i++) {
        BT_APP_DEV_T dev;
        bool is_peer = false;

        if (!bt_app_dev_get(i, &dev)) {
            continue;
        }
        if ('\0' != dev.name[0]) {
            snprintf(s_dev_txt[i], sizeof(s_dev_txt[i]), "%s", dev.name);
        } else {
            snprintf(s_dev_txt[i], sizeof(s_dev_txt[i]), "%s", "(未命名)");
        }
        is_peer = (NULL != peer && '\0' != peer[0] && 0 == strcmp(dev.name, peer));
        if (is_peer && conn) {
            snprintf(s_right_txt[i], sizeof(s_right_txt[i]), "%s", "已连接");
        } else if (is_peer) {
            snprintf(s_right_txt[i], sizeof(s_right_txt[i]), "%s", "连接中");
        } else {
            snprintf(s_right_txt[i], sizeof(s_right_txt[i]), "%d dB", (int)dev.rssi);
        }
        s_items[m].text = s_dev_txt[i];
        s_items[m].right = s_right_txt[i];
        s_items[m].danger_del = false;
        s_items[m].ud = (void *)(intptr_t)i; /* 原始设备下标，on_click 原样带回 */
        m++;
    }
    ui_ds_list_set_items(s_ls, s_items, m);

    /* set_items 重建后高亮失效：按名字找回当前连接的设备行再设 */
    if (conn && NULL != peer && '\0' != peer[0]) {
        for (i = 0; i < m; i++) {
            if (0 == strcmp(s_items[i].text, peer)) {
                ui_ds_list_set_active(s_ls, ui_ds_list_item(s_ls, i));
                break;
            }
        }
    }

    /* ---- 空态文案（n==0 时列表显示空态）按状态切换 ---- */
    if (!on) {
        empty = "蓝牙未开启";
    } else if (BT_APP_SCANNING == st) {
        empty = "正在扫描…";
    } else if (0 == n) {
        empty = (BT_APP_SCANNING == s_prev_st) ? "没有发现设备"
                                              : "点右上角「扫描」查找设备";
    }
    if (NULL != empty) {
        if (0 != strcmp(empty, s_empty_buf)) {
            snprintf(s_empty_buf, sizeof(s_empty_buf), "%s", empty);
            ui_ds_list_set_empty_text(s_ls, s_empty_buf);
        }
    } else {
        s_empty_buf[0] = '\0'; /* 有结果：空态不显示，缓存清掉 */
    }
    s_prev_st = st;
}

static void tick_cb(lv_timer_t *t)
{
    (void)t;
    bt_refresh();
}

ui_ds_page_t *ui_bt_create(lv_obj_t *parent, ui_bt_cb_t on_back)
{
    ui_ds_page_cfg_t cfg = {0};
    ui_ds_list_cfg_t lcfg = {0};
    lv_obj_t *body = NULL;
    lv_obj_t *row = NULL;
    lv_obj_t *lbl = NULL;

    if (NULL != s_pg) {
        return s_pg; /* 只建一次 */
    }
    s_back_cb = on_back;

    cfg.title = "蓝牙";
    cfg.back = UI_DS_BACK_CB;
    cfg.on_back = on_back;
    cfg.primary_text = "扫描";
    cfg.primary_cb = scan_toggle_cb;
    cfg.status0 = NULL;
    s_pg = ui_ds_page_shell(parent, &cfg);
    lv_obj_add_flag(ui_ds_page_root(s_pg), LV_OBJ_FLAG_HIDDEN);

    body = ui_ds_page_body(s_pg); /* 320x332 无内边距（ds_deco remove_style_all）：
                                   * 12 的页边距由下面显式坐标给出（同 ui_wifi 传 x=12 的口径） */

    /* 开关行（高 48 透明容器，与显示页"免息屏"行同款布局）：
     * 左标签"蓝牙" + 右侧开关按钮 132x40。body 无 pad：
     * 容器 (12,12) → 屏幕 [12,124 307,171 296x48] */
    row = lv_obj_create(body);
    lv_obj_remove_style_all(row);
    lv_obj_set_pos(row, 12, 12);
    lv_obj_set_size(row, 296, 48);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    lbl = ui_ds_status_line(row, 0, 16, 88, "蓝牙", UI_DS_ST_INFO); /* INFO=TEXT_MID；
                                     * 屏幕 [12,140 …]（验收坐标），按钮 (96,4)→[108,128 239,167] */
    if (NULL != lbl) {
        lv_obj_set_style_text_color(lbl, lv_color_hex(UI_COL_TEXT_MID), 0);
    }
    s_sw_btn = ui_ds_btn_at(row, 96, 4, 132, "关", UI_DS_BTN_SECONDARY, power_toggle_cb);

    /* 设备列表：(12,68) → 屏幕 [12,180 307,431 296x252] */
    lcfg.empty_text = "蓝牙未开启";
    lcfg.on_click = list_click_cb;
    lcfg.on_del = NULL;
    s_ls = ui_ds_list(s_pg, body, 12, 68, 296, 252, &lcfg);

    return s_pg;
}

void ui_bt_on_show(void)
{
    if (NULL == s_pg) {
        return;
    }
    s_last_st = -1; /* 强制刷一次：拿最新开关/扫描/连接态重排列表 */
    s_last_n = -1;
    bt_refresh();
    if (NULL == s_timer) {
        s_timer = lv_timer_create(tick_cb, 400, NULL);
    }
}

void ui_bt_on_hide(void)
{
    if (NULL != s_timer) {
        lv_timer_delete(s_timer);
        s_timer = NULL;
    }
}
