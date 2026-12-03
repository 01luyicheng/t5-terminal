/**
 * @file ui_dl.c
 * @brief 下载页实现（设计系统 v2 M3.1 迁移：ui_ds 组件库版）：URL 输入 +
 *        历史 + 进度条，1s 定时器读引擎快照
 *
 * 线程约定（原样保留）：本文件全部逻辑都在 LVGL 线程里；网络在工作线程
 * （http_dl.c），两侧只通过 http_dl_status() 快照交换数据，UI 永不等待网络。
 *
 * M3.1 迁移说明（设计文档 docs/design_system_v2.md §5.1 ui_dl 行）：
 * - 骨架：ui_ds_page_shell(BACK_LAUNCHER, primary="历史")——页头/返回键/
 *   主操作槽/内容区/状态行组件拥有；"历史"进页头主操作槽（原 URL 框旁
 *   60x36 独立钮删除，输入框扩为全宽 304）；
 * - 输入框迁 ui_ds_textfield：聚焦自动 ui_kbd_bind、on_hide 由 shell 统一
 *   unbind（键盘义务组件化，原 ta_focus_cb 手写删除）；
 * - 开始/停止拆两钮显隐切换（开始=PRIMARY / 停止=SECONDARY，原单钮复用
 *   改底色 AMBER 的写法收编为组件语义档；memo"停止=SECONDARY"先例）；
 * - 历史弹层迁 ui_ds_modal content 型（M3.1 组件增量）+ ui_ds_list 内挂：
 *   遮罩/面板/底部"关闭"钮组件内定，历史行迁组件行（按下态/DOT 截断），
 *   点选回填输入框（原语义保留）；
 * - 状态反馈（连接中/下载中/完成/错误）迁 shell 状态行（§4.1 底线：一切
 *   反馈走 ui_ds_page_status）。
 *
 * 保留的既有修复（波 2a/2c/G6/G8 成果，一条不丢）：
 * - 下载完成/失败在状态翻转沿 ui_notify_post（DONE/ERROR，防重入纪律，
 *   ABORTED 用户主动停止不提示）；post 覆盖页面存活期；
 * - M3.4 总审 dl 红点源：tick 的 DONE 支路 http_dl_mark_done_seen()——
 *   用户在页（含挂后台页存活期）看到"完成"=已看；页已销毁的后台完成靠
 *   引擎"完成未看"簿记点亮启动器红点（置位沿/口径见 http_dl.h）；
 * - 下载受理即记历史（失败也能快速重试），KV 写失败显式提示（建议4）；
 * - hist(1.3KB)+joined(1.3KB) 放静态区不占 LVGL 线程栈（G6）；
 * - 完成沿检测：RUN/CONNECT 之外回 IDLE/ERROR 也允许下次完成再刷新文件页；
 * - 服务器无长度时显示"已收 KB"、进度条置 0；fmt_bytes uint64（4GB+）；
 * - on_hide 只收键盘不停下载（后台跑完，on_show 补刷文件页）；
 * - destroy 先删 timer 再删页（定时器回调不触悬垂指针，G8）。
 *
 * 组件库化后的行为差异（设计文档模板收敛项，非回归）：
 * - 返回键先关历史弹层再导航（原返回键直接回启动器，弹层残留到下次回页
 *   ——shell 统一语义顺带修复）；
 * - on_show 状态行复位为引导语"PC 端先起服务：…"（shell 统一行为，原保留
 *   上次状态）；
 * - 输入框 232 → 304 全宽（"历史"进页头主操作槽）。
 */

#include "ui_dl.h"
#include "ui_font.h"
#include "ui_kbd.h"    /* ui_kbd_set_raw_cb 防御收键盘（原样保留） */
#include "ui_files.h"  /* 完成后自动刷新文件页 */
#include "ui_notify.h" /* 完成/失败全局事件 */
#include "ui_app.h"    /* UI_APP_ID_DL */
#include "ui_ds.h"     /* M3.1：设计系统组件库 */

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

/* ---------- 页对象（骨架由 ui_ds 拥有） ---------- */

static lv_obj_t *s_page = NULL;       /* 注册表 page 容器（timer 判活用） */
static ui_ds_page_t *s_pg = NULL;     /* 页骨架（shell） */
static lv_obj_t *s_ta_url = NULL;     /* URL 输入框（ui_ds_textfield） */
static lv_obj_t *s_btn_go = NULL;     /* 开始钮（PRIMARY，忙时隐藏） */
static lv_obj_t *s_btn_stop = NULL;   /* 停止钮（SECONDARY，忙时显示） */
static bool s_btn_busy = false;       /* 双钮显隐态缓存（沿触发） */
static lv_obj_t *s_lbl_file = NULL;   /* 目标文件名行 */
static lv_obj_t *s_bar = NULL;        /* 进度条 */
static lv_obj_t *s_lbl_prog = NULL;   /* 已收/总量 + 速率 */
static bool s_refresh_files_on_done = false; /* 完成后自动刷新文件页，只刷一次 */
static bool s_visible = false;        /* 页前台可见（红点口径：隐藏态 tick 不得清"完成未看"） */
static lv_timer_t *s_timer = NULL;    /* G8：进度定时器句柄，destroy 时删除 */
static HTTP_DL_STATE_E s_prev_state = HTTP_DL_IDLE; /* notify 只在状态翻转沿 post */

/* 历史弹层（ui_ds_modal content 型 + ui_ds_list） */
static ui_ds_modal_t *s_hist_modal = NULL;
static ui_ds_list_t *s_hist_list = NULL;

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

/* ---------- 历史弹层（ui_ds_modal content 型 + ui_ds_list） ---------- */

/** 弹层关闭沿（遮罩/关闭钮/返回键都会走）：列表结构已随弹窗销毁，摘引用 */
static void hist_closed_cb(void *ud)
{
    (void)ud;
    s_hist_modal = NULL;
    s_hist_list = NULL;
}

/* 点选一条历史：填入输入框并关弹层（原语义保留：替代旧循环小钮的
 * "看不见第几条"）。ud = s_hist_buf[i]（LVGL 线程私有静态区，弹层存活期
 * 内容不变），按指针反查序号保留"已填入历史 n/5"反馈 */
static void hist_pick_cb(const ui_ds_list_item_t *it)
{
    const char *url = (const char *)it->ud;
    int idx = -1;

    if (NULL == url || '\0' == url[0]) {
        return;
    }
    for (int i = 0; i < DL_HIST_MAX; i++) {
        if (s_hist_buf[i] == url) {
            idx = i;
            break;
        }
    }
    if (idx < 0) {
        return;
    }
    lv_textarea_set_text(s_ta_url, url);
    ui_ds_page_status_fmt(s_pg, UI_DS_ST_INFO, "已填入历史 %d/%d", idx + 1, DL_HIST_MAX);

    if (NULL != s_hist_modal) {
        ui_ds_modal_close(s_hist_modal); /* 组件幂等；on_cancel 沿摘引用 */
        s_hist_modal = NULL;
    }
}

/* "历史"（页头主操作槽）：弹层列表展示全部历史 URL，直接点选填入 */
static void hist_open(void)
{
    ui_ds_modal_cfg_t dlg = {0};
    ui_ds_modal_t *m = NULL;
    ui_ds_list_cfg_t lcfg = {0};
    ui_ds_list_item_t rows[DL_HIST_MAX];
    lv_obj_t *content = NULL;
    int n = 0;

    /* 输入框可能正持有键盘：收起，避免键盘顶(y256)盖住弹层下半（原样保留） */
    ui_kbd_hide();

    n = __hist_load(s_hist_buf, DL_HIST_MAX);

    /* content 型弹窗（M3.1 组件增量）：300x292 面板居中 y110（底 402 不越页），
     * 遮罩/底部"关闭"钮组件内定，点遮罩/关闭/返回键都走 on_cancel 通道 */
    dlg.title = "下载历史";
    dlg.content_h = 200;
    dlg.on_cancel = hist_closed_cb;
    m = ui_ds_modal_open(s_pg, &dlg);
    s_hist_modal = m;

    content = ui_ds_modal_content(m);
    if (NULL == content) {
        return; /* 理论不达（刚打开成功）：防御 */
    }

    /* 历史列表：行构建/按下态/空态/DOT 截断组件化（URL 纯 ASCII，DOT 兜底） */
    lcfg.empty_text = "还没有下载历史";
    lcfg.on_click = hist_pick_cb;
    s_hist_list = ui_ds_list(s_pg, content, 0, 0, 280, 200, &lcfg);

    for (int i = 0; i < n; i++) {
        rows[i].text = s_hist_buf[i];
        rows[i].right = NULL;
        rows[i].danger_del = false;
        rows[i].ud = s_hist_buf[i];
    }
    ui_ds_list_set_items(s_hist_list, rows, n);
}

/* ---------- 开始 / 停止 ---------- */

static void go_cb(void *user_data)
{
    (void)user_data;

    if (http_dl_busy()) {
        http_dl_stop(); /* 双保险：开始钮忙态已隐藏（timer 沿切换） */
        return;
    }

    {
        char url[HTTP_DL_URL_MAX + 1] = {0};

        ui_ds_textfield_text(s_ta_url, url, sizeof(url));
        if ('\0' == url[0]) {
            ui_ds_page_status(s_pg, "先填 URL（例 http://192.0.2.3:8000/a.zip）",
                              UI_DS_ST_INFO);
            return;
        }
        if (0 != strncmp(url, "http://", 7)) {
            ui_ds_page_status(s_pg, "只支持 http:// 明文（不支持 https）", UI_DS_ST_INFO);
            return;
        }
        if (NET_APP_ONLINE != net_app_state()) {
            ui_ds_page_status(s_pg, "Wi-Fi 未连接，先去配置页联网", UI_DS_ST_WARN);
            return;
        }
        if (FS_APP_STORAGE_TF != fs_app_storage()) {
            ui_ds_page_status(s_pg, "TF 卡未挂载，不能下载", UI_DS_ST_WARN);
            return;
        }
        if (0 != http_dl_start(url)) {
            ui_ds_page_status(s_pg, "启动失败（忙或参数非法）", UI_DS_ST_ERR);
            return;
        }
        /* 下载受理即记历史：失败也能快速重试；写失败给一句提示（建议4），
         * 随后 1s 定时器会用"连接中…"覆盖，只作短暂提醒 */
        if (!__hist_push(url)) {
            ui_ds_page_status(s_pg, "提示：下载历史保存失败（KV 满？）", UI_DS_ST_WARN);
        }
        lv_bar_set_value(s_bar, 0, LV_ANIM_OFF); /* 清上一单的进度残影 */
        ui_ds_status_line_set(s_lbl_prog, "", UI_DS_ST_DIM);
        ui_ds_status_line_set(s_lbl_file, "", UI_DS_ST_ACCENT);
    }
}

static void stop_cb(void *user_data)
{
    (void)user_data;
    http_dl_stop();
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

    if (NULL == s_page || NULL == s_pg) {
        return;
    }
    if (!http_dl_status(&st)) {
        return;
    }

    /* 双钮显隐（沿触发）：忙=停止(SECONDARY)显示/开始隐藏，闲反之。
     * 原单钮复用改字改色的写法收编为组件语义档（运行中停止钮=次操作） */
    {
        bool busy = http_dl_busy();

        if (busy != s_btn_busy) {
            s_btn_busy = busy;
            if (busy) {
                lv_obj_add_flag(s_btn_go, LV_OBJ_FLAG_HIDDEN);
                lv_obj_remove_flag(s_btn_stop, LV_OBJ_FLAG_HIDDEN);
            } else {
                lv_obj_remove_flag(s_btn_go, LV_OBJ_FLAG_HIDDEN);
                lv_obj_add_flag(s_btn_stop, LV_OBJ_FLAG_HIDDEN);
            }
        }
    }

    if ('\0' != st.name[0]) {
        char buf[96];

        snprintf(buf, sizeof(buf), "存为：%s", st.name);
        ui_ds_status_line_set(s_lbl_file, buf, UI_DS_ST_ACCENT);
    }

    if (http_dl_busy() || HTTP_DL_DONE == st.state) {
        char got_s[24];
        char total_s[24];
        char prog_s[64];

        fmt_bytes(st.got, got_s, sizeof(got_s));
        if (0 != st.total) {
            fmt_bytes(st.total, total_s, sizeof(total_s));
            lv_bar_set_value(s_bar, (int32_t)(st.got * 100 / st.total), LV_ANIM_OFF);
            snprintf(prog_s, sizeof(prog_s), "%s / %s · %u KB/s", got_s, total_s,
                     (unsigned)(st.rate_bps / 1024));
            ui_ds_status_line_set(s_lbl_prog, prog_s, UI_DS_ST_DIM);
        } else {
            /* 服务器没给长度：显示"已收 KB"，进度条置不确定感的中值 0 */
            lv_bar_set_value(s_bar, 0, LV_ANIM_OFF);
            snprintf(prog_s, sizeof(prog_s), "已收 %s · %u KB/s", got_s,
                     (unsigned)(st.rate_bps / 1024));
            ui_ds_status_line_set(s_lbl_prog, prog_s, UI_DS_ST_DIM);
        }
    }

    /* 状态行反馈（shell 拥有，y380）：IDLE 不动状态行——让上一次完成/失败
     * 的信息留在屏上 */
    switch (st.state) {
    case HTTP_DL_CONNECT:
        ui_ds_page_status(s_pg, "连接中…", UI_DS_ST_WARN);
        break;
    case HTTP_DL_RUN:
        ui_ds_page_status(s_pg, "下载中…", UI_DS_ST_OK);
        break;
    case HTTP_DL_DONE:
        /* 红点"完成未看"清除（M3.4 总审 dl 源）：必须加"页前台可见"条件——
         * 页隐藏（被通知弹回/1s 关闭窗口内）时 tick 仍会跑，无条件清除会让
         * 启动器红点永不亮（19 号复核 §7-5）。只有用户在本页亲眼看到 DONE
         * 才算已看；页已销毁则 tick 停，标志留存 → 红点亮（口径见 http_dl.h） */
        if (s_visible) {
            http_dl_mark_done_seen();
        }
        ui_ds_page_status(s_pg, "完成", UI_DS_ST_OK);
        /* 无论用户当前停在哪页都刷文件列表：页面对象开机已全建，
         * ui_files_refresh 与本定时器同在 LVGL 线程，跨页调用安全 */
        if (s_refresh_files_on_done) {
            s_refresh_files_on_done = false;
            ui_files_refresh();
        }
        break;
    case HTTP_DL_ABORTED:
        ui_ds_page_status(s_pg, st.err[0] ? st.err : "已中止", UI_DS_ST_WARN);
        break;
    case HTTP_DL_ERROR:
        ui_ds_page_status(s_pg, st.err[0] ? st.err : "下载失败", UI_DS_ST_ERR);
        break;
    case HTTP_DL_IDLE:
    default:
        break;
    }

    /* 完成/失败只在状态翻转沿 post 全局事件（防重入纪律见 ui_notify.h，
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

void ui_dl_create(lv_obj_t *parent)
{
    ui_ds_page_cfg_t page_cfg = {0};
    lv_obj_t *body = NULL;
    lv_obj_t *desc = NULL;

    if (NULL != s_pg) {
        return;
    }

    s_page = parent;

    /* 引擎初始化（幂等）：常驻下载线程在这里拉起 */
    if (0 != http_dl_init()) {
        PR_ERR("DL init failed");
    }

    /* 页骨架：标题/右上返回/主操作槽"历史"/内容区/底部状态行全部组件拥有。
     * 返回语义 BACK_LAUNCHER（按需页→启动器，下载后台照跑，on_hide 只收键盘） */
    page_cfg.title = "下载";
    page_cfg.back = UI_DS_BACK_LAUNCHER;
    page_cfg.primary_text = "历史"; /* 页头主操作槽（原 URL 框旁独立钮迁此） */
    page_cfg.primary_cb = hist_open;
    page_cfg.status0 = "PC 端先起服务：python3 -m http.server 8000";
    s_pg = ui_ds_page_shell(parent, &page_cfg);
    body = ui_ds_page_body(s_pg);

    (void)ui_ds_hint(body, 8, 0, 304, "下载 URL（http://）");

    /* URL 输入框：聚焦自动 bind、on_hide 由 shell 统一 unbind（组件化）。
     * 全宽 304（原 232+"历史"钮 60 → "历史"进页头主操作槽） */
    s_ta_url = ui_ds_textfield(s_pg, body, 8, 22, 304, 40, NULL, HTTP_DL_URL_MAX, false);

    /* 开始/停止双钮显隐（沿切换见 timer_cb）：开始=主操作 PRIMARY，
     * 停止=次操作 SECONDARY（memo 先例），高度 40 触控达标 */
    s_btn_go = ui_ds_btn_at(body, 8, 70, 148, "开始", UI_DS_BTN_PRIMARY, go_cb);
    s_btn_stop = ui_ds_btn_at(body, 164, 70, 148, "停止", UI_DS_BTN_SECONDARY, stop_cb);
    lv_obj_add_flag(s_btn_stop, LV_OBJ_FLAG_HIDDEN); /* 初始空闲：只显开始 */

    s_lbl_file = ui_ds_status_line(body, 8, 118, 304, "", UI_DS_ST_ACCENT);

    s_bar = lv_bar_create(body);
    lv_obj_set_pos(s_bar, 8, 140);
    lv_obj_set_size(s_bar, 304, 14);
    lv_bar_set_range(s_bar, 0, 100);
    lv_bar_set_value(s_bar, 0, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(s_bar, lv_color_hex(UI_COL_CARD), 0);
    lv_obj_set_style_bg_color(s_bar, lv_color_hex(UI_COL_PRIMARY), LV_PART_INDICATOR);

    s_lbl_prog = ui_ds_status_line(body, 8, 160, 304, "", UI_DS_ST_DIM);

    /* 三行说明（下载目录/示例/断点续传语义，原样保留；WRAP 多行） */
    desc = ui_ds_status_line(body, 8, 186, 304,
                             "下载目录 " HTTP_DL_DIR "\n"
                             "例：http://192.0.2.3:8000/file.zip\n"
                             "中断保留 .part；完成后文件页可见",
                             UI_DS_ST_DIM);
    lv_label_set_long_mode(desc, LV_LABEL_LONG_WRAP);

    s_timer = lv_timer_create(timer_cb, 1000, NULL); /* 进度每秒刷一次，与速率采样同拍 */

    PR_NOTICE("DL page ready (ui_ds)");
}

void ui_dl_on_show(void)
{
    /* shell 生命周期：状态行复位为引导语（模板收敛项，见文件头差异说明） */
    ui_ds_page_on_show(s_pg);
    s_refresh_files_on_done = true; /* 回到本页时若刚好完成过，补一次文件页刷新 */
    s_visible = true;
}

void ui_dl_on_hide(void)
{
    /* 下载继续后台跑（这是本页价值：收文件不占前台）；只收起键盘 */
    s_visible = false; /* 红点口径：离开本页即"未看"，隐藏态 tick 不得清标志 */
    ui_kbd_set_raw_cb(NULL);
    ui_kbd_hide();

    /* shell 生命周期：收键盘（textfield bind 过则统一 unbind）+ 关历史弹层 +
     * 清状态行——切走后弹层/状态不应残留到下次回页 */
    ui_ds_page_on_hide(s_pg);
}

/**
 * @brief G8 销毁回调：删定时器 + 清全部 static 指针（规矩见 ui_app.h 注释）
 *
 * 定时器回调会触碰本页全部控件，必须在控件销毁前摘除，否则 ON_DEMAND
 * 销毁路径（ui_app.c __app_close_exec）拆页后定时器下一拍读到悬垂指针
 * 直接崩溃。幂等：重复调用安全。
 */
void ui_dl_destroy(void)
{
    if (NULL != s_timer) {
        lv_timer_del(s_timer);
        s_timer = NULL;
    }
    /* 删页根即整页回收：body 控件/历史弹层全是页根子孙件；
     * shell 结构随 root 的 LV_EVENT_DELETE 释放 */
    ui_ds_page_delete(s_pg);
    s_pg = NULL;
    s_page = NULL;
    s_ta_url = NULL;
    s_btn_go = NULL;
    s_btn_stop = NULL;
    s_lbl_file = NULL;
    s_bar = NULL;
    s_lbl_prog = NULL;
    s_hist_modal = NULL; /* 弹窗挂页根，随页面对象树连带回收，只清指针 */
    s_hist_list = NULL;
    s_btn_busy = false;
    s_prev_state = HTTP_DL_IDLE; /* 重建后沿检测重新起步 */
    s_refresh_files_on_done = false;
    s_visible = false;
    PR_NOTICE("DL page destroyed (ui_ds)");
}
