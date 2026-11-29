/**
 * @file ui_dl.c
 * @brief 下载页实现：URL 输入框 + 历史 + 进度条，1s 定时器读引擎快照
 *
 * 线程约定：本文件全部逻辑都在 LVGL 线程里；网络在工作线程（http_dl.c），
 * 两侧只通过 http_dl_status() 快照交换数据，UI 永不等待网络。
 *
 * 波 2a 打磨：
 * - "历"小钮改"历史"弹层列表（UI_MODAL 规范：遮罩 + 300 面板 + 40 高按钮），
 *   历史 URL 直接点选填入，替代旧循环小钮；
 * - 下载完成/失败在状态翻转沿调 ui_notify_post（DONE/ERROR，弹回本页），
 *   人不在本页时事件区可见——注意定时器随页面销毁，post 只覆盖页面存活期；
 * - 输入框常态描边 UI_COL_BORDER、聚焦 UI_COL_PRIMARY；右上补返回键回启动器。
 */

#include "ui_dl.h"
#include "ui_font.h"
#include "ui_kbd.h"
#include "ui_files.h"
#include "ui_theme.h" /* 波 2a：设计令牌（色板/间距/弹窗规范） */
#include "ui_notify.h" /* 波 2a：完成/失败全局事件 */
#include "ui_app.h" /* UI_APP_ID_DL / ui_app_launch（返回键） */

#include "http_dl.h"
#include "fs_app.h"
#include "net_app.h"

#include "tal_api.h"
#include "tal_kv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define KV_DL_HIST "dl_hist" /* 历史 URL，'\n' 分隔，最新的在最前，最多 5 条 */
#define DL_HIST_MAX 5

static lv_obj_t *s_page = NULL;
static lv_obj_t *s_ta_url = NULL;
static lv_obj_t *s_btn_go = NULL;     /* 开始/停止 复用按钮 */
static lv_obj_t *s_lbl_state = NULL;  /* 状态行（中文） */
static lv_obj_t *s_lbl_file = NULL;   /* 目标文件名 */
static lv_obj_t *s_bar = NULL;        /* 进度条 */
static lv_obj_t *s_lbl_prog = NULL;   /* 已收/总量 + 速率 */
static bool s_refresh_files_on_done = false; /* 完成后自动刷新文件页，只刷一次 */
static lv_timer_t *s_timer = NULL;    /* G8：进度定时器句柄，destroy 时删除 */
static lv_obj_t *s_hist_dlg = NULL;   /* 波 2a：历史弹层（挂 s_page，M1 按需页规矩） */
static HTTP_DL_STATE_E s_prev_state = HTTP_DL_IDLE; /* 波 2a：notify 只在状态翻转沿 post */

/* G6：hist(1.3KB)+joined(1.3KB) 放 LVGL 线程栈（8KB）太奢侈，改静态区。
 * 仅 LVGL 线程调用（定时器/事件回调），LVGL 单线程天然无重入，无需加锁 */
static char s_hist_buf[DL_HIST_MAX][HTTP_DL_URL_MAX + 1];
static char s_hist_joined[DL_HIST_MAX * (HTTP_DL_URL_MAX + 1)];

/* ---------- URL 历史 ---------- */

static int __hist_load(char out[][HTTP_DL_URL_MAX + 1], int max)
{
    uint8_t *val = NULL;
    size_t len = 0;
    int n = 0;

    if (OPRT_OK != tal_kv_get(KV_DL_HIST, &val, &len) || NULL == val || 0 == len) {
        if (NULL != val) {
            tal_kv_free(val);
        }
        return 0;
    }

    {
        /* KV 里是 '\n' 分隔的整串，逐条切出来（串尾一定有 '\0' 兜底） */
        char *tmp = (char *)tal_malloc(len + 1);

        if (NULL != tmp) {
            memcpy(tmp, val, len);
            tmp[len] = '\0';
            char *save = NULL;
            char *line = strtok_r(tmp, "\n", &save);

            while (NULL != line && n < max) {
                snprintf(out[n], HTTP_DL_URL_MAX + 1, "%s", line);
                n++;
                line = strtok_r(NULL, "\n", &save);
            }
            tal_free(tmp);
        }
    }
    tal_kv_free(val);

    return n;
}

static bool __hist_push(const char *url)
{
    int n = __hist_load(s_hist_buf, DL_HIST_MAX);
    int used = 0;
    int kept = 0;

    /* 新 URL 放最前，旧条目去重后跟在后面，总条数封顶 5（move-to-front） */
    used = snprintf(s_hist_joined, sizeof(s_hist_joined), "%s", url);
    for (int i = 0; i < n && kept < DL_HIST_MAX - 1; i++) {
        if (0 == strcmp(s_hist_buf[i], url)) {
            continue;
        }
        {
            int w = snprintf(s_hist_joined + used, sizeof(s_hist_joined) - used, "\n%s",
                             s_hist_buf[i]);

            if (w < 0 || used + w >= (int)sizeof(s_hist_joined)) {
                break; /* 空间到顶：后面的历史舍弃，宁短勿溢 */
            }
            used += w;
            kept++;
        }
    }

    /* 建议4：KV 写失败不再静默——返回给调用方给提示（历史存不上意味着
     * "快速重试"失效，用户该知道） */
    return (OPRT_OK == tal_kv_set(KV_DL_HIST, (const uint8_t *)s_hist_joined,
                                  strlen(s_hist_joined)));
}

/* ---------- 历史弹层（波 2a：UI_MODAL 规范，替代旧"历"循环小钮） ---------- */

static void hist_dlg_close(void)
{
    if (NULL != s_hist_dlg) {
        lv_obj_delete(s_hist_dlg);
        s_hist_dlg = NULL;
    }
}

/* 点选一条历史：填入输入框并关弹层（替代旧循环小钮的"看不见第几条"） */
static void hist_pick_cb(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);

    if (idx < 0 || idx >= DL_HIST_MAX || '\0' == s_hist_buf[idx][0]) {
        return;
    }
    lv_textarea_set_text(s_ta_url, s_hist_buf[idx]);
    lv_label_set_text_fmt(s_lbl_state, "已填入历史 %d/%d", idx + 1, DL_HIST_MAX);
    hist_dlg_close();
}

static void hist_mask_cb(lv_event_t *e)
{
    (void)e;
    hist_dlg_close(); /* 点遮罩空白处 = 关闭 */
}

/* "历史"按钮：弹层列表展示全部历史 URL，直接点选填入 */
static void hist_open_cb(lv_event_t *e)
{
    lv_obj_t *panel = NULL;
    lv_obj_t *list = NULL;
    lv_obj_t *lbl = NULL;
    int n = 0;
    int y = 0;

    (void)e;
    hist_dlg_close(); /* 幂等：重复触发先关旧的 */
    ui_kbd_hide();    /* 输入框可能正持有键盘：收起，避免压住弹层列表 */

    n = __hist_load(s_hist_buf, DL_HIST_MAX);

    /* 遮罩：全内容区黑 60%（UI_MODAL_SCRIM_OPA），挂 s_page（M1 规矩：
     * 按需应用弹层不得挂 screen），CLICKABLE 吃掉下层点击，点空白关闭 */
    s_hist_dlg = lv_obj_create(s_page);
    lv_obj_remove_style_all(s_hist_dlg);
    lv_obj_set_size(s_hist_dlg, 320, 412);
    lv_obj_set_pos(s_hist_dlg, 0, 0);
    lv_obj_set_style_bg_color(s_hist_dlg, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_hist_dlg, UI_MODAL_SCRIM_OPA, 0);
    lv_obj_remove_flag(s_hist_dlg, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_hist_dlg, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_hist_dlg, hist_mask_cb, LV_EVENT_CLICKED, NULL);

    /* 面板：宽 300（UI_MODAL_PANEL_W），圆角 8（UI_RADIUS_MODAL） */
    panel = lv_obj_create(s_hist_dlg);
    lv_obj_remove_style_all(panel);
    lv_obj_set_size(panel, UI_MODAL_PANEL_W, 296);
    lv_obj_set_pos(panel, 10, 58);
    lv_obj_set_style_bg_color(panel, lv_color_hex(UI_COL_PANEL), 0);
    lv_obj_set_style_bg_opa(panel, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(panel, lv_color_hex(UI_COL_BORDER), 0);
    lv_obj_set_style_border_width(panel, 1, 0);
    lv_obj_set_style_radius(panel, UI_RADIUS_MODAL, 0);
    lv_obj_remove_flag(panel, LV_OBJ_FLAG_SCROLLABLE);

    lbl = lv_label_create(panel);
    lv_label_set_text(lbl, "下载历史");
    lv_obj_set_style_text_font(lbl, &lv_font_cjk_16, 0);
    lv_obj_set_style_text_color(lbl, lv_color_hex(UI_COL_TEXT_HI), 0);
    lv_obj_set_pos(lbl, 12, 10);

    /* 列表区：行高 UI_ROW_H 34（列表行豁免，行宽全宽达标） */
    list = lv_obj_create(panel);
    lv_obj_remove_style_all(list);
    lv_obj_set_pos(list, 12, 38);
    lv_obj_set_size(list, UI_MODAL_PANEL_W - 24, 192);
    lv_obj_set_style_pad_all(list, 0, 0);
    lv_obj_set_style_pad_row(list, 3, 0);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
    lv_obj_add_flag(list, LV_OBJ_FLAG_SCROLLABLE);

    if (0 == n) {
        lbl = lv_label_create(list);
        lv_label_set_text(lbl, "还没有下载历史");
        lv_obj_set_style_text_font(lbl, &lv_font_cjk_16, 0);
        lv_obj_set_style_text_color(lbl, lv_color_hex(UI_COL_TEXT_MID), 0);
    } else {
        for (int i = 0; i < n; i++) {
            lv_obj_t *row = lv_button_create(list);
            lv_obj_t *rlbl = NULL;

            lv_obj_set_size(row, UI_MODAL_PANEL_W - 24, UI_ROW_H);
            lv_obj_set_style_bg_color(row, lv_color_hex(UI_COL_CARD), 0);
            lv_obj_set_style_bg_color(row, lv_color_hex(UI_COL_PRESSED), LV_STATE_PRESSED);
            lv_obj_set_style_radius(row, UI_RADIUS, 0);
            lv_obj_set_style_border_width(row, 0, 0);
            lv_obj_set_style_shadow_width(row, 0, 0);
            lv_obj_set_style_pad_all(row, 6, 0);
            lv_obj_add_event_cb(row, hist_pick_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);

            /* URL 纯 ASCII，DOT 截断即可；user_data 传索引，s_hist_buf 是
             * LVGL 线程私有静态区（见顶部 G6 注释），弹层存活期内容不变 */
            rlbl = lv_label_create(row);
            lv_label_set_text(rlbl, s_hist_buf[i]);
            lv_obj_set_style_text_font(rlbl, &lv_font_cjk_16, 0);
            lv_obj_set_style_text_color(rlbl, lv_color_hex(UI_COL_TEXT_HI), 0);
            lv_obj_set_width(rlbl, UI_MODAL_PANEL_W - 24 - 12);
            lv_label_set_long_mode(rlbl, LV_LABEL_LONG_DOT);
            lv_obj_center(rlbl);
        }
    }

    /* 关闭按钮：UI_MODAL_BTN_W/H（72x40），底色取弹窗"取消"规范（禁用灰） */
    y = lv_obj_get_y(list) + lv_obj_get_height(list) + 12;
    {
        lv_obj_t *close = lv_button_create(panel);

        lv_obj_set_size(close, UI_MODAL_BTN_W, UI_MODAL_BTN_H);
        lv_obj_set_pos(close, UI_MODAL_PANEL_W - UI_MODAL_BTN_W - 12, y);
        lv_obj_set_style_bg_color(close, lv_color_hex(UI_COL_MODAL_CANCEL), 0);
        lv_obj_set_style_bg_color(close, lv_color_hex(UI_COL_PRESSED), LV_STATE_PRESSED);
        lv_obj_set_style_radius(close, UI_RADIUS, 0);
        lv_obj_set_style_border_width(close, 0, 0);
        lv_obj_set_style_shadow_width(close, 0, 0);
        lv_obj_set_style_pad_all(close, 0, 0);
        lv_obj_add_event_cb(close, hist_mask_cb, LV_EVENT_CLICKED, NULL);
        lbl = lv_label_create(close);
        lv_label_set_text(lbl, "关闭");
        lv_obj_set_style_text_font(lbl, &lv_font_cjk_16, 0);
        lv_obj_set_style_text_color(lbl, lv_color_hex(UI_COL_TEXT_HI), 0);
        lv_obj_center(lbl);
    }
}

/* ---------- 开始 / 停止 ---------- */

static void go_cb(lv_event_t *e)
{
    (void)e;

    if (http_dl_busy()) {
        http_dl_stop();
        return;
    }

    {
        const char *url = lv_textarea_get_text(s_ta_url);

        if (NULL == url || '\0' == url[0]) {
            lv_label_set_text(s_lbl_state, "先填 URL（例 http://192.0.2.3:8000/a.zip）");
            return;
        }
        if (0 != strncmp(url, "http://", 7)) {
            lv_label_set_text(s_lbl_state, "只支持 http:// 明文（不支持 https）");
            return;
        }
        if (NET_APP_ONLINE != net_app_state()) {
            lv_label_set_text(s_lbl_state, "Wi-Fi 未连接，先去配置页联网");
            return;
        }
        if (FS_APP_STORAGE_TF != fs_app_storage()) {
            lv_label_set_text(s_lbl_state, "TF 卡未挂载，不能下载");
            return;
        }
        if (0 != http_dl_start(url)) {
            lv_label_set_text(s_lbl_state, "启动失败（忙或参数非法）");
            return;
        }
        /* 下载受理即记历史：失败也能快速重试；写失败给一句提示（建议4），
         * 随后 1s 定时器会用"连接中…"覆盖，只作短暂提醒 */
        if (!__hist_push(url)) {
            lv_label_set_text(s_lbl_state, "提示：下载历史保存失败（KV 满？）");
        }
        lv_bar_set_value(s_bar, 0, LV_ANIM_OFF); /* 清上一单的进度残影 */
        lv_label_set_text(s_lbl_prog, "");
        lv_label_set_text(s_lbl_file, "");
    }
}

static void ta_focus_cb(lv_event_t *e)
{
    (void)e;
    ui_kbd_bind(s_ta_url);
}

/* 波 2a：右上返回键回启动器（下载后台照跑，见 ui_dl_on_hide 注释） */
static void back_btn_cb(lv_event_t *e)
{
    (void)e;
    ui_app_launch(UI_APP_ID_LAUNCHER);
}

/* ---------- 显示格式 ---------- */

/* 建议6：入参改 uint64，配合引擎侧 got/total 的 4GB+ 支持 */
static void fmt_bytes(uint64_t b, char *out, int len)
{
    unsigned long long whole = (unsigned long long)b;

    if (b >= 1024ull * 1024ull * 1024ull) {
        snprintf(out, len, "%llu.%llu GB", whole / (1024ull * 1024ull * 1024ull),
                 (whole % (1024ull * 1024ull * 1024ull)) * 10 / (1024ull * 1024ull * 1024ull));
    } else if (b >= 1024ull * 1024ull) {
        snprintf(out, len, "%llu.%llu MB", whole / (1024ull * 1024ull),
                 (whole % (1024ull * 1024ull)) * 10 / (1024ull * 1024ull));
    } else if (b >= 1024ull) {
        snprintf(out, len, "%llu KB", whole / 1024ull);
    } else {
        snprintf(out, len, "%llu B", whole);
    }
}

/* ---------- 1s 定时器：读快照刷 UI ---------- */

static void timer_cb(lv_timer_t *t)
{
    HTTP_DL_STATUS_T st;
    (void)t;

    if (NULL == s_page) {
        return;
    }
    if (!http_dl_status(&st)) {
        return;
    }

    /* 按钮态：忙时变"停止"（底色波 2c 收编 UI_COL_AMBER——运行中=忙碌暖橙，
     * 色板已补齐，不再保留字面量） */
    if (NULL != s_btn_go) {
        lv_obj_t *lbl = lv_obj_get_child(s_btn_go, 0);

        if (NULL != lbl) {
            lv_label_set_text(lbl, http_dl_busy() ? "停止" : "开始");
        }
        lv_obj_set_style_bg_color(s_btn_go,
                                  lv_color_hex(http_dl_busy() ? UI_COL_AMBER : UI_COL_PRIMARY), 0);
    }

    if ('\0' != st.name[0] && NULL != s_lbl_file) {
        lv_label_set_text_fmt(s_lbl_file, "存为：%s", st.name);
    }

    if (http_dl_busy() || HTTP_DL_DONE == st.state) {
        char got_s[24];
        char total_s[24];

        fmt_bytes(st.got, got_s, sizeof(got_s));
        if (0 != st.total) {
            fmt_bytes(st.total, total_s, sizeof(total_s));
            if (NULL != s_bar) {
                lv_bar_set_value(s_bar, (int32_t)(st.got * 100 / st.total), LV_ANIM_OFF);
            }
            if (NULL != s_lbl_prog) {
                lv_label_set_text_fmt(s_lbl_prog, "%s / %s · %u KB/s", got_s, total_s,
                                      (unsigned)(st.rate_bps / 1024));
            }
        } else {
            /* 服务器没给长度：显示"已收 KB"，进度条置不确定感的中值 0 */
            if (NULL != s_bar) {
                lv_bar_set_value(s_bar, 0, LV_ANIM_OFF);
            }
            if (NULL != s_lbl_prog) {
                lv_label_set_text_fmt(s_lbl_prog, "已收 %s · %u KB/s", got_s,
                                      (unsigned)(st.rate_bps / 1024));
            }
        }
    }

    if (NULL != s_lbl_state) {
        switch (st.state) {
        case HTTP_DL_IDLE:
            /* 空闲态不动状态行：让上一次完成/失败的信息留在屏上 */
            break;
        case HTTP_DL_CONNECT:
            lv_label_set_text(s_lbl_state, "连接中…");
            lv_obj_set_style_text_color(s_lbl_state, lv_color_hex(UI_COL_WARN), 0);
            break;
        case HTTP_DL_RUN:
            lv_label_set_text(s_lbl_state, "下载中…");
            lv_obj_set_style_text_color(s_lbl_state, lv_color_hex(UI_COL_OK), 0);
            break;
        case HTTP_DL_DONE:
            lv_label_set_text(s_lbl_state, "完成");
            lv_obj_set_style_text_color(s_lbl_state, lv_color_hex(UI_COL_OK), 0);
            /* 无论用户当前停在哪页都刷文件列表：页面对象开机已全建，
             * ui_files_refresh 与本定时器同在 LVGL 线程，跨页调用安全 */
            if (s_refresh_files_on_done) {
                s_refresh_files_on_done = false;
                ui_files_refresh();
            }
            break;
        case HTTP_DL_ABORTED:
            lv_label_set_text(s_lbl_state, st.err[0] ? st.err : "已中止");
            lv_obj_set_style_text_color(s_lbl_state, lv_color_hex(UI_COL_WARN), 0);
            break;
        case HTTP_DL_ERROR:
            lv_label_set_text(s_lbl_state, st.err[0] ? st.err : "下载失败");
            lv_obj_set_style_text_color(s_lbl_state, lv_color_hex(UI_COL_ERR_TEXT), 0);
            break;
        default:
            break;
        }
    }

    /* 波 2a：完成/失败只在状态翻转沿 post 全局事件（防重入纪律见 ui_notify.h，
     * RING 类禁止每拍 post，DONE/ERROR 同理）。ABORTED 是用户主动停止，不提示。
     * 事件文案 ≤4 汉字（事件区可视宽 68px）："下载完成"/"下载失败"已逐字核对
     * lv_font_cjk_16 字表。本定时器随页面销毁删除，post 覆盖页面存活期（页面
     * 已关时下载引擎照跑，下次进页沿检测重新起步——快照不丢，只是不开门提醒） */
    if (HTTP_DL_DONE == st.state && s_prev_state != HTTP_DL_DONE) {
        ui_notify_post(UI_NOTIFY_DONE, "下载完成", UI_APP_ID_DL);
    } else if (HTTP_DL_ERROR == st.state && s_prev_state != HTTP_DL_ERROR) {
        ui_notify_post(UI_NOTIFY_ERROR, "下载失败", UI_APP_ID_DL);
    }
    s_prev_state = st.state;

    /* 完成沿检测：RUN/DONE 之外回到 IDLE/ERROR 等态时也允许下次完成再刷新 */
    if (HTTP_DL_RUN == st.state || HTTP_DL_CONNECT == st.state) {
        s_refresh_files_on_done = true;
    }
}

/* ---------- 页面构建 ---------- */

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

    lv_obj_t *lbl = lv_label_create(btn);

    lv_label_set_text(lbl, text);
    lv_obj_set_style_text_font(lbl, &lv_font_cjk_16, 0);
    lv_obj_set_style_text_color(lbl, lv_color_hex(0xffffff), 0);
    lv_obj_center(lbl);

    if (NULL != cb) {
        lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);
    }

    return btn;
}

void ui_dl_create(lv_obj_t *parent)
{
    s_page = parent;

    /* 引擎初始化（幂等）：常驻下载线程在这里拉起 */
    if (0 != http_dl_init()) {
        PR_ERR("DL init failed");
    }

    lv_obj_t *l1 = lv_label_create(parent);

    lv_label_set_text(l1, "下载 URL（http://）");
    lv_obj_set_style_text_font(l1, &lv_font_cjk_16, 0);
    lv_obj_set_style_text_color(l1, lv_color_hex(UI_COL_TEXT_MID), 0);
    lv_obj_set_pos(l1, 8, 8);
    lv_obj_set_width(l1, 236); /* 返回键占右侧 252..312，标题让位 */

    /* 波 2a：右上返回键回启动器（对齐其他按需页，触控 60x40） */
    btn_new(parent, 252, 0, 60, 40, "返回", UI_COL_BORDER, back_btn_cb);

    s_ta_url = lv_textarea_create(parent);
    lv_obj_set_pos(s_ta_url, 8, 44);
    lv_obj_set_size(s_ta_url, 232, 36);
    lv_obj_set_style_bg_color(s_ta_url, lv_color_hex(UI_COL_PANEL), 0);
    lv_obj_set_style_bg_opa(s_ta_url, LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(s_ta_url, lv_color_hex(UI_COL_TEXT_HI), 0);
    /* 波 2a：常态描边中性灰，聚焦主色（原常态即主色，聚焦无变化可辨） */
    lv_obj_set_style_border_color(s_ta_url, lv_color_hex(UI_COL_BORDER), 0);
    lv_obj_set_style_border_color(s_ta_url, lv_color_hex(UI_COL_PRIMARY), LV_STATE_FOCUSED);
    lv_obj_set_style_border_width(s_ta_url, 1, 0);
    lv_obj_set_style_radius(s_ta_url, UI_RADIUS, 0);
    lv_obj_set_style_pad_all(s_ta_url, 6, 0);
    lv_obj_set_style_text_font(s_ta_url, &lv_font_cjk_16, 0);
    lv_textarea_set_one_line(s_ta_url, true);
    lv_textarea_set_max_length(s_ta_url, HTTP_DL_URL_MAX);
    lv_obj_add_event_cb(s_ta_url, ta_focus_cb, LV_EVENT_FOCUSED, NULL);

    /* 波 2a："历"32x36 循环小钮 → "历史"60x36，点击弹层列表点选填入 */
    btn_new(parent, 252, 44, 60, 36, "历史", UI_COL_BORDER, hist_open_cb);

    s_btn_go = btn_new(parent, 8, 88, 148, 40, "开始", UI_COL_PRIMARY, go_cb);

    s_lbl_state = lv_label_create(parent);
    lv_label_set_text(s_lbl_state, "PC 端先起服务：python3 -m http.server 8000");
    lv_obj_set_style_text_font(s_lbl_state, &lv_font_cjk_16, 0);
    lv_obj_set_style_text_color(s_lbl_state, lv_color_hex(UI_COL_TEXT_MID), 0);
    lv_obj_set_pos(s_lbl_state, 8, 140);
    lv_obj_set_width(s_lbl_state, 304);
    lv_label_set_long_mode(s_lbl_state, LV_LABEL_LONG_DOT);

    s_lbl_file = lv_label_create(parent);
    lv_label_set_text(s_lbl_file, "");
    lv_obj_set_style_text_font(s_lbl_file, &lv_font_cjk_16, 0);
    lv_obj_set_style_text_color(s_lbl_file, lv_color_hex(UI_COL_ACCENT), 0);
    lv_obj_set_pos(s_lbl_file, 8, 164);
    lv_obj_set_width(s_lbl_file, 304);
    lv_label_set_long_mode(s_lbl_file, LV_LABEL_LONG_DOT);

    s_bar = lv_bar_create(parent);
    lv_obj_set_pos(s_bar, 8, 190);
    lv_obj_set_size(s_bar, 304, 14);
    lv_bar_set_range(s_bar, 0, 100);
    lv_bar_set_value(s_bar, 0, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(s_bar, lv_color_hex(UI_COL_CARD), 0);
    lv_obj_set_style_bg_color(s_bar, lv_color_hex(UI_COL_PRIMARY), LV_PART_INDICATOR);

    s_lbl_prog = lv_label_create(parent);
    lv_label_set_text(s_lbl_prog, "");
    lv_obj_set_style_text_font(s_lbl_prog, &lv_font_cjk_16, 0);
    lv_obj_set_style_text_color(s_lbl_prog, lv_color_hex(UI_COL_TEXT_LO), 0);
    lv_obj_set_pos(s_lbl_prog, 8, 212);
    lv_obj_set_width(s_lbl_prog, 304);
    lv_label_set_long_mode(s_lbl_prog, LV_LABEL_LONG_DOT);

    {
        lv_obj_t *l2 = lv_label_create(parent);

        lv_label_set_text(l2,
                          "下载目录 " HTTP_DL_DIR "\n"
                          "例：http://192.0.2.3:8000/file.zip\n"
                          "中断保留 .part；完成后文件页可见");
        lv_obj_set_style_text_font(l2, &lv_font_cjk_16, 0);
        lv_obj_set_style_text_color(l2, lv_color_hex(UI_COL_TEXT_LO), 0);
        lv_obj_set_pos(l2, 8, 248);
        lv_obj_set_width(l2, 304);
        lv_label_set_long_mode(l2, LV_LABEL_LONG_WRAP);
    }

    s_timer = lv_timer_create(timer_cb, 1000, NULL); /* 进度每秒刷一次，与速率采样同拍 */

    PR_NOTICE("DL page ready");
}

void ui_dl_on_show(void)
{
    s_refresh_files_on_done = true; /* 回到本页时若刚好完成过，补一次文件页刷新 */
}

void ui_dl_on_hide(void)
{
    /* 下载继续后台跑（这是本页价值：收文件不占前台）；只收起键盘 */
    ui_kbd_set_raw_cb(NULL);
    ui_kbd_hide();
}

/**
 * @brief G8 销毁回调：删定时器 + 清全部 static 指针（规矩见 ui_app.h 注释）
 *
 * 定时器回调会触碰本页全部控件，必须在控件销毁前摘除，否则 ON_DEMAND
 * 销毁路径（ui_app.c __app_close_exec，M1 ui_app.c 339-355 行）拆页后
 * 定时器下一拍读到悬垂指针直接崩溃。幂等：重复调用安全；RESIDENT 阶段
 * 本函数不会被调，转 ON_DEMAND 时把注册表 destroy 字段指到这里即可。
 */
void ui_dl_destroy(void)
{
    if (NULL != s_timer) {
        lv_timer_del(s_timer);
        s_timer = NULL;
    }
    s_page = NULL;
    s_ta_url = NULL;
    s_btn_go = NULL;
    s_lbl_state = NULL;
    s_lbl_file = NULL;
    s_bar = NULL;
    s_lbl_prog = NULL;
    s_hist_dlg = NULL; /* 弹层挂 s_page，随页面对象树连带回收，只清指针 */
    s_prev_state = HTTP_DL_IDLE; /* 重建后沿检测重新起步 */
    s_refresh_files_on_done = false;
    PR_NOTICE("DL page destroyed");
}
