/**
 * @file ui_wifi.c
 * @brief Wi-Fi 扫描子页（设置页第 6 子页）：网络列表 + 扫描
 *
 * r4a1：原全屏覆盖层（SSID/密码输入框、连接/保存按钮、5 条旧结果行）废除，
 * 形态收敛为 ui_ds_page_shell 页壳 + ui_ds_list 网络列表，与另外 5 个设置
 * 子页一致。选网络 = 点行回调 on_pick(idx)（回填走设置页 Wi-Fi 子页）；
 * 连接/保存 = 设置页 Wi-Fi 子页"保存"（既有逻辑）。扫描在 net_app 的
 * worker 线程里执行，这里只读结果，不在 LVGL 线程做 RF 操作。
 */
#include "ui_wifi.h"

#include "ui_ds.h"
#include "net_app.h"
#include "tal_api.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* 行文本静态存储：ui_ds_list_item_t 的 text/right 是引用、组件不拷贝 */
static char s_ssid_txt[NET_APP_SCAN_MAX][33];
static char s_right_txt[NET_APP_SCAN_MAX][16];
static ui_ds_list_item_t s_items[NET_APP_SCAN_MAX];

static ui_ds_page_t *s_pg = NULL;   /* 页壳（根容器初始隐藏） */
static ui_ds_list_t *s_ls = NULL;   /* 网络列表 */
static ui_wifi_back_cb_t s_back_cb = NULL;
static ui_wifi_pick_cb_t s_pick_cb = NULL;
static lv_timer_t *s_timer = NULL;
static int s_last_st = -1;          /* 上次刷新时的扫描状态（变化才重建） */
static int s_last_n = -1;           /* 上次刷新时的结果数量（变化才重建） */

/* 点结果行：从 item->ud 取回扫描结果下标，交给设置页回填 */
static void list_click_cb(const ui_ds_list_item_t *it)
{
    if (NULL == it || NULL == s_pick_cb) {
        return;
    }
    s_pick_cb((int)(intptr_t)it->ud);
}

/* 页头"扫描"按钮：失败（通常正在扫描）给一句反馈；成功后由 500ms 定时器
 * 检测状态变化刷成"扫描中…" */
static void scan_start_cb(void)
{
    if (OPRT_OK != net_app_scan_start()) {
        ui_ds_page_status(s_pg, "扫描正在进行", UI_DS_ST_WARN);
    }
}

/* 按状态/数量重建列表与状态行（仅在二者与上次不同时执行，别每 500ms 重建） */
static void scan_refresh(void)
{
    int st = net_app_scan_state();
    int n = net_app_scan_count();
    int i = 0;
    int m = 0;
    char buf[64];
    bool online = (NET_APP_ONLINE == net_app_state());
    const char *cur_ssid = online ? net_app_ssid() : NULL;

    if (st == s_last_st && n == s_last_n) {
        return;
    }
    s_last_st = st;
    s_last_n = n;

    switch (st) {
    case 1:
        ui_ds_page_status(s_pg, "扫描中…", UI_DS_ST_WARN);
        break;
    case 2:
        snprintf(buf, sizeof(buf), "找到 %d 个网络", n);
        ui_ds_page_status(s_pg, buf, UI_DS_ST_OK);
        break;
    case 3:
        ui_ds_page_status(s_pg, "扫描失败，请点「扫描」重试", UI_DS_ST_ERR);
        break;
    default:
        ui_ds_page_status(s_pg, "点「扫描」开始", UI_DS_ST_INFO);
        break;
    }

    m = 0;
    for (i = 0; i < n && i < NET_APP_SCAN_MAX; i++) {
        NET_APP_AP_T ap;
        bool is_cur = false;

        if (!net_app_scan_get(i, &ap)) {
            continue;
        }
        if (ap.ssid[0] != '\0') {
            snprintf(s_ssid_txt[i], sizeof(s_ssid_txt[i]), "%s", ap.ssid);
        } else {
            snprintf(s_ssid_txt[i], sizeof(s_ssid_txt[i]), "%s", "(隐藏网络)");
        }
        is_cur = (online && NULL != cur_ssid && 0 == strcmp(ap.ssid, cur_ssid));
        if (is_cur) {
            snprintf(s_right_txt[i], sizeof(s_right_txt[i]), "%s", "已连接");
        } else if (0 == ap.security) {
            snprintf(s_right_txt[i], sizeof(s_right_txt[i]), "%s", "开放");
        } else {
            snprintf(s_right_txt[i], sizeof(s_right_txt[i]), "%d dB", (int)ap.rssi);
        }
        s_items[m].text = s_ssid_txt[i];
        s_items[m].right = s_right_txt[i];
        s_items[m].danger_del = false;
        s_items[m].ud = (void *)(intptr_t)i; /* 原始扫描下标，on_click 原样带回 */
        m++;
    }
    ui_ds_list_set_items(s_ls, s_items, m);

    /* set_items 重建后高亮失效：按名字找回当前网络行再设。r4a1b P2：列表项
     * 按 m 压紧（get 失败被跳过时 m != 原始下标），须用 s_items[i].text 比较，
     * 不能再按原始下标取 s_ssid_txt[i] */
    if (online) {
        for (i = 0; i < m; i++) {
            if (0 == strcmp(s_items[i].text, cur_ssid)) {
                ui_ds_list_set_active(s_ls, ui_ds_list_item(s_ls, i));
                break;
            }
        }
    }
}

static void tick_cb(lv_timer_t *t)
{
    (void)t;
    if (NULL == s_pg) {
        return;
    }
    scan_refresh();
}

ui_ds_page_t *ui_wifi_create(lv_obj_t *parent, ui_wifi_back_cb_t on_back, ui_wifi_pick_cb_t on_pick)
{
    ui_ds_page_cfg_t cfg = {0};
    ui_ds_list_cfg_t lcfg = {0};
    lv_obj_t *body = NULL;

    if (NULL != s_pg) {
        return s_pg; /* 只建一次 */
    }
    s_back_cb = on_back;
    s_pick_cb = on_pick;

    cfg.title = "选择网络";
    cfg.back = UI_DS_BACK_CB;
    cfg.on_back = on_back;
    cfg.primary_text = "扫描";
    cfg.primary_cb = scan_start_cb;
    cfg.status0 = NULL;
    s_pg = ui_ds_page_shell(parent, &cfg);
    lv_obj_add_flag(ui_ds_page_root(s_pg), LV_OBJ_FLAG_HIDDEN);

    body = ui_ds_page_body(s_pg);
    lcfg.empty_text = "没有扫描到网络";
    lcfg.on_click = list_click_cb;
    lcfg.on_del = NULL;
    s_ls = ui_ds_list(s_pg, body, 12, 0, 296, 332, &lcfg);

    return s_pg;
}

void ui_wifi_on_show(void)
{
    if (NULL == s_pg) {
        return;
    }
    s_last_st = -1; /* 强制刷一次：拿最新连接态重排列表与高亮 */
    s_last_n = -1;
    scan_refresh();
    /* r4a1b P1：每次进入都自动扫描（正在扫描中则不重复发起）。扫描期间列表
     * 先显示旧结果、状态行"扫描中…"，完成后由 500ms 定时器更新 */
    if (1 != net_app_scan_state()) {
        (void)net_app_scan_start();
    }
    if (NULL == s_timer) {
        s_timer = lv_timer_create(tick_cb, 500, NULL);
    }
}

void ui_wifi_on_hide(void)
{
    if (NULL != s_timer) {
        lv_timer_delete(s_timer);
        s_timer = NULL;
    }
}
