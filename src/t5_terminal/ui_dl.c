/**
 * @file ui_dl.c
 * @brief 下载页实现：URL 输入框 + 历史 + 进度条，1s 定时器读引擎快照
 *
 * 线程约定：本文件全部逻辑都在 LVGL 线程里；网络在工作线程（http_dl.c），
 * 两侧只通过 http_dl_status() 快照交换数据，UI 永不等待网络。
 */

#include "ui_dl.h"
#include "ui_font.h"
#include "ui_kbd.h"
#include "ui_files.h"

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

/* "历史"按钮：循环把上一条历史填进输入框，不用列表控件，省纵向空间 */
static void hist_cycle_cb(lv_event_t *e)
{
    static int idx = 0;
    int n = __hist_load(s_hist_buf, DL_HIST_MAX);

    (void)e;
    if (0 == n) {
        lv_label_set_text(s_lbl_state, "还没有下载历史");
        return;
    }
    if (idx >= n) {
        idx = 0;
    }
    lv_textarea_set_text(s_ta_url, s_hist_buf[idx]);
    lv_label_set_text_fmt(s_lbl_state, "历史 %d/%d", idx + 1, n);
    idx++;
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

    /* 按钮态：忙时变"停止" */
    if (NULL != s_btn_go) {
        lv_obj_t *lbl = lv_obj_get_child(s_btn_go, 0);

        if (NULL != lbl) {
            lv_label_set_text(lbl, http_dl_busy() ? "停止" : "开始");
        }
        lv_obj_set_style_bg_color(s_btn_go, lv_color_hex(http_dl_busy() ? 0xb45309 : 0x2563eb), 0);
    }

    if ('\0' != st.name[0] && NULL != s_lbl_file) {
        lv_label_set_text_fmt(s_lbl_file, "存为: %s", st.name);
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
            lv_obj_set_style_text_color(s_lbl_state, lv_color_hex(0xfbbf24), 0);
            break;
        case HTTP_DL_RUN:
            lv_label_set_text(s_lbl_state, "下载中…");
            lv_obj_set_style_text_color(s_lbl_state, lv_color_hex(0x4ade80), 0);
            break;
        case HTTP_DL_DONE:
            lv_label_set_text(s_lbl_state, "完成");
            lv_obj_set_style_text_color(s_lbl_state, lv_color_hex(0x4ade80), 0);
            /* 无论用户当前停在哪页都刷文件列表：页面对象开机已全建，
             * ui_files_refresh 与本定时器同在 LVGL 线程，跨页调用安全 */
            if (s_refresh_files_on_done) {
                s_refresh_files_on_done = false;
                ui_files_refresh();
            }
            break;
        case HTTP_DL_ABORTED:
            lv_label_set_text(s_lbl_state, st.err[0] ? st.err : "已中止");
            lv_obj_set_style_text_color(s_lbl_state, lv_color_hex(0xfbbf24), 0);
            break;
        case HTTP_DL_ERROR:
            lv_label_set_text(s_lbl_state, st.err[0] ? st.err : "下载失败");
            lv_obj_set_style_text_color(s_lbl_state, lv_color_hex(0xf87171), 0);
            break;
        default:
            break;
        }
    }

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
    lv_obj_set_style_bg_color(btn, lv_color_hex(0x4b5f7d), LV_STATE_PRESSED);
    lv_obj_set_style_radius(btn, 4, 0);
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
    lv_obj_set_style_text_color(l1, lv_color_hex(0x94a3b8), 0);
    lv_obj_set_pos(l1, 8, 4);

    s_ta_url = lv_textarea_create(parent);
    lv_obj_set_pos(s_ta_url, 8, 24);
    lv_obj_set_size(s_ta_url, 232, 36);
    lv_obj_set_style_bg_color(s_ta_url, lv_color_hex(0x111827), 0);
    lv_obj_set_style_bg_opa(s_ta_url, LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(s_ta_url, lv_color_hex(0xe5e7eb), 0);
    lv_obj_set_style_border_color(s_ta_url, lv_color_hex(0x2563eb), 0);
    lv_obj_set_style_border_width(s_ta_url, 1, 0);
    lv_obj_set_style_radius(s_ta_url, 6, 0);
    lv_obj_set_style_pad_all(s_ta_url, 6, 0);
    lv_obj_set_style_text_font(s_ta_url, &lv_font_cjk_16, 0);
    lv_textarea_set_one_line(s_ta_url, true);
    lv_textarea_set_max_length(s_ta_url, HTTP_DL_URL_MAX);
    lv_obj_add_event_cb(s_ta_url, ta_focus_cb, LV_EVENT_FOCUSED, NULL);

    btn_new(parent, 246, 24, 32, 36, "历", 0x334155, hist_cycle_cb);

    s_btn_go = btn_new(parent, 8, 68, 148, 38, "开始", 0x2563eb, go_cb);

    s_lbl_state = lv_label_create(parent);
    lv_label_set_text(s_lbl_state, "PC 端先起服务: python3 -m http.server 8000");
    lv_obj_set_style_text_font(s_lbl_state, &lv_font_cjk_16, 0);
    lv_obj_set_style_text_color(s_lbl_state, lv_color_hex(0x94a3b8), 0);
    lv_obj_set_pos(s_lbl_state, 8, 118);
    lv_obj_set_width(s_lbl_state, 304);
    lv_label_set_long_mode(s_lbl_state, LV_LABEL_LONG_DOT);

    s_lbl_file = lv_label_create(parent);
    lv_label_set_text(s_lbl_file, "");
    lv_obj_set_style_text_font(s_lbl_file, &lv_font_cjk_16, 0);
    lv_obj_set_style_text_color(s_lbl_file, lv_color_hex(0x7dd3fc), 0);
    lv_obj_set_pos(s_lbl_file, 8, 142);
    lv_obj_set_width(s_lbl_file, 304);
    lv_label_set_long_mode(s_lbl_file, LV_LABEL_LONG_DOT);

    s_bar = lv_bar_create(parent);
    lv_obj_set_pos(s_bar, 8, 168);
    lv_obj_set_size(s_bar, 304, 14);
    lv_bar_set_range(s_bar, 0, 100);
    lv_bar_set_value(s_bar, 0, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(s_bar, lv_color_hex(0x1e293b), 0);
    lv_obj_set_style_bg_color(s_bar, lv_color_hex(0x2563eb), LV_PART_INDICATOR);

    s_lbl_prog = lv_label_create(parent);
    lv_label_set_text(s_lbl_prog, "");
    lv_obj_set_style_text_font(s_lbl_prog, &lv_font_cjk_16, 0);
    lv_obj_set_style_text_color(s_lbl_prog, lv_color_hex(0x64748b), 0);
    lv_obj_set_pos(s_lbl_prog, 8, 190);
    lv_obj_set_width(s_lbl_prog, 304);
    lv_label_set_long_mode(s_lbl_prog, LV_LABEL_LONG_DOT);

    {
        lv_obj_t *l2 = lv_label_create(parent);

        lv_label_set_text(l2,
                          "下载目录 " HTTP_DL_DIR "\n"
                          "例: http://192.0.2.3:8000/file.zip\n"
                          "中断保留 .part；完成后文件页可见");
        lv_obj_set_style_text_font(l2, &lv_font_cjk_16, 0);
        lv_obj_set_style_text_color(l2, lv_color_hex(0x64748b), 0);
        lv_obj_set_pos(l2, 8, 226);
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
    s_refresh_files_on_done = false;
    PR_NOTICE("DL page destroyed");
}
